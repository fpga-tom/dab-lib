#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_playback.h"
#include "receiver_session.h"
#include "dab/config.h"
#include "dab/core/fic.h"
#include "dab/core/null_detect.h"
#include "dab/core/ofdm.h"
#include "dab/core/prs_acquire.h"
#include "dab/core/prs_fft.h"
#include "dab/core/prs_score.h"
#include "dab/core/sample_history.h"
#include "dab/core/sync.h"
#include "dab/core/tframe.h"
#include "dab/core/msc.h"
#include "dab/hal/sdr_device.h"
#include "dab/hal/rtlsdr_device.h"
#include "dab/hal/sdrplay_device.h"
#include "dab/os/os_time.h"
#if defined(DAB_RECEIVE_NO_MAIN)
#include "dab/receive.h"
#include "receive_audio_internal.h"
#include "receive_catalog_internal.h"
#include "receive_measurement_internal.h"
#include "receive_snapshot_internal.h"
#endif
#include "dab/simd/simd.h"

#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
void dab_gui_embedded_audio_status_reset(void);
void dab_gui_embedded_audio_ensemble_metadata_update(const dab_fic_database_t *database);
void dab_gui_embedded_audio_status_update(int locked,
                                          int has_receiver_snr,
                                          float receiver_snr_db,
                                          int has_spectrum_cn,
                                          float spectrum_cn_db,
                                          int has_rf_level,
                                          float rf_level_dbfs,
                                          float prs_score);
void dab_gui_embedded_audio_process_superframe(const dab_msc_dabplus_superframe_t *superframe);
#endif

typedef dab_sample_history_t history_buffer_t;

typedef struct {
    int pending;
    int predicted;
    dab_null_event_t event;
    dab_prs_candidate_t candidate;
} pending_candidate_t;

typedef struct {
    uint64_t acquisition_started_ns;
    uint64_t last_acquisition_duration_ns;
    uint64_t lock_started_ns;
    uint32_t loss_count;
    uint32_t reacquisition_count;
    int ever_locked;
} receive_sync_diagnostics_t;

typedef struct {
    char magic[8];
    uint32_t symbol_count;
    int8_t softbits[DAB_TFRAME_FIC_SYMBOLS][2][1536];
} fic_symbol_dump_t;

typedef struct {
    char magic[8];
    uint32_t symbol_count;
    float carriers[DAB_TFRAME_FIC_SYMBOLS][2][1536];
} fic_carrier_dump_t;

typedef struct {
    char magic[8];
    uint32_t symbol_count;
    float carriers[DAB_TFRAME_FIC_SYMBOLS][2][1537];
} fic_diff_dump_t;

typedef struct {
    char magic[8];
    uint32_t symbol_count;
    float carriers[DAB_TFRAME_FIC_SYMBOLS + 1u][2][1537];
} fic_active_dump_t;

typedef struct {
    char magic[8];
    uint32_t symbol_count;
    float carriers[DAB_TFRAME_FIC_SYMBOLS + 1u][2][1537];
} fic_raw_active_dump_t;

typedef struct {
    char magic[8];
    uint32_t fft_samples;
    float bins[2][2048];
} prs_fft_dump_t;

static volatile sig_atomic_t g_stop_requested = 0;
static int g_debug_logs = 1;

#if !defined(DAB_RECEIVE_NO_MAIN)
void dab_receiver_session_reset_stop(void) {
    g_stop_requested = 0;
}

void dab_receiver_session_request_stop(void) {
    g_stop_requested = 1;
}
#endif

#if defined(DAB_RECEIVE_NO_MAIN)
static void receive_set_real_adapter_requested(const char *driver, int enabled) {
    const char *name;

    if (driver == 0) {
        return;
    }
    name = strcmp(driver, "rtlsdr") == 0 ? "DAB_RTLSDR_USE_REAL" : "DAB_SDRPLAY_USE_REAL";
#if defined(_WIN32)
    (void)_putenv_s(name, enabled != 0 ? "1" : "0");
#else
    (void)setenv(name, enabled != 0 ? "1" : "0", 1);
#endif
}

static uint8_t receive_core_sample_rate_index(const dab_msc_dabplus_superframe_t *superframe) {
    if (superframe->dac_rate != 0u) {
        return (uint8_t)(superframe->sbr_flag != 0u ? 6u : 3u);
    }

    return (uint8_t)(superframe->sbr_flag != 0u ? 8u : 5u);
}

static uint8_t receive_extension_sample_rate_index(const dab_msc_dabplus_superframe_t *superframe) {
    return (uint8_t)(superframe->dac_rate != 0u ? 3u : 5u);
}

static uint32_t receive_output_sample_rate(const dab_msc_dabplus_superframe_t *superframe) {
    return superframe->dac_rate != 0u ? 48000u : 32000u;
}

static uint32_t receive_channel_count(const dab_msc_dabplus_superframe_t *superframe) {
    return superframe->aac_channel_mode != 0u ? 2u : 1u;
}

static uint32_t receive_build_asc(const dab_msc_dabplus_superframe_t *superframe,
                                  uint8_t *asc,
                                  uint32_t asc_capacity) {
    uint32_t asc_length = 0u;
    const uint8_t core_sr = receive_core_sample_rate_index(superframe);

    if (superframe == 0 || asc == 0 || asc_capacity < 7u) {
        return 0u;
    }

    asc[asc_length++] = (uint8_t)((2u << 3u) | (core_sr >> 1u));
    asc[asc_length++] = (uint8_t)(((core_sr & 1u) << 7u) |
                                  (receive_channel_count(superframe) << 3u) |
                                  0x04u);

    if (superframe->sbr_flag != 0u) {
        asc[asc_length++] = 0x56u;
        asc[asc_length++] = 0xE5u;
        asc[asc_length] = (uint8_t)(0x80u | (receive_extension_sample_rate_index(superframe) << 3u));
        if (superframe->ps_flag != 0u) {
            asc[asc_length] = (uint8_t)(asc[asc_length] | 0x05u);
        }
        asc_length++;
        if (superframe->ps_flag != 0u) {
            asc[asc_length++] = 0x48u;
            asc[asc_length++] = 0x80u;
        }
    }

    return asc_length;
}

static int receive_emit_superframe(dab_receive_callback_t callback,
                                   void *user,
                                   uint32_t service_id,
                                   uint64_t frequency_hz,
                                   const dab_msc_dabplus_superframe_t *superframe,
                                   dab_receive_audio_format_state_t *format_state) {
    dab_receive_event_t event = {0};
    uint8_t asc[8] = {0};
    int format_changed;
    uint32_t au_index;

    if (callback == 0 || superframe == 0 || superframe->superframe_data == 0 ||
        format_state == 0) {
        return 0;
    }

    event.type = DAB_RECEIVE_EVENT_AUDIO_FORMAT;
    event.service_id = service_id;
    event.frequency_hz = frequency_hz;
    event.sample_rate = receive_output_sample_rate(superframe);
    event.channels = receive_channel_count(superframe);
    event.asc = asc;
    event.asc_length = receive_build_asc(superframe, asc, sizeof(asc));
    event.generation = superframe->generation;
    format_changed = dab_receive_audio_format_update(format_state,
                                                     service_id,
                                                     frequency_hz,
                                                     event.sample_rate,
                                                     event.channels,
                                                     asc,
                                                     event.asc_length);
    if (format_changed < 0 || (format_changed > 0 && callback(&event, user) != 0)) {
        return -1;
    }

    for (au_index = 0u; au_index < superframe->au_count; ++au_index) {
        if (superframe->au_length[au_index] == 0u) {
            continue;
        }
        event = (dab_receive_event_t){0};
        event.type = DAB_RECEIVE_EVENT_AUDIO_AU;
        event.service_id = service_id;
        event.frequency_hz = frequency_hz;
        event.audio_data = superframe->superframe_data + superframe->au_start[au_index];
        event.audio_length = superframe->au_length[au_index];
        event.generation = superframe->generation;
        event.audio_unit_index = au_index;
        event.audio_unit_start = superframe->au_start[au_index];
        event.audio_crc_valid = superframe->au_crc_valid[au_index];
        if (callback(&event, user) != 0) {
            return -1;
        }
    }

    return 0;
}

static int receive_emit_status(dab_receive_callback_t callback,
                               void *user,
                               dab_receive_event_type_t type,
                               const char *message) {
    dab_receive_event_t event = {0};

    if (callback == 0) {
        return 0;
    }

    event.type = type;
    event.message = message;
    return callback(&event, user);
}

static uint32_t receive_dropped_blocks(const char *driver, const dab_sdr_stream_t *stream) {
    if (stream == 0) {
        return 0u;
    }
    return driver != 0 && strcmp(driver, "rtlsdr") == 0
        ? dab_rtlsdr_stream_dropped_blocks(stream)
        : dab_sdrplay_stream_dropped_blocks(stream);
}

static int receive_emit_snapshot(const dab_receive_config_t *config,
                                 uint64_t *sequence,
                                 const dab_sdr_block_view_t *block,
                                 const dab_stream_config_t *stream_config,
                                 uint64_t blocks_received,
                                 const char *driver,
                                 dab_sdr_stream_t *stream,
                                 const dab_sync_t *sync,
                                 const dab_fic_state_t *fic,
                                 const dab_msc_state_t *msc,
                                 const dab_prs_rf_input_metrics_t *rf_input,
                                 const dab_sdrplay_config_t *sdrplay_config,
                                 uint64_t input_block_interval_ns,
                                 uint64_t processing_latency_ns,
                                 uint32_t processing_late_count,
                                 const receive_sync_diagnostics_t *sync_diagnostics,
                                 int selected_sid_valid,
                                 uint32_t selected_sid) {
    dab_receive_snapshot_t snapshot;
    dab_sdr_stream_diagnostics_t diagnostics = {0};
    dab_sdrplay_gain_diagnostics_t gain_diagnostics = {0};
    dab_msc_dabplus_debug_t msc_audio = {0};
    const dab_msc_dabplus_debug_t *msc_audio_ptr = 0;

    if (config == 0 || config->snapshot == 0 || sequence == 0 || block == 0 ||
        stream_config == 0) {
        return 0;
    }

    if (selected_sid_valid != 0 && msc != 0 &&
        dab_msc_get_primary_dabplus_debug(msc, selected_sid, &msc_audio) == 0) {
        msc_audio_ptr = &msc_audio;
    }

    (*sequence)++;
    dab_receive_snapshot_build(&snapshot,
                               *sequence,
                               block->timestamp_ns,
                               stream_config->center_freq_hz,
                               stream_config->sample_rate,
                               blocks_received,
                               receive_dropped_blocks(driver, stream),
                               sync,
                               fic,
                               msc,
                               msc_audio_ptr);
    if (rf_input != 0 && rf_input->sample_count != 0u) {
        snapshot.adc_peak_dbfs = rf_input->peak_dbfs;
        snapshot.adc_crest_factor_db = rf_input->crest_factor_db;
        snapshot.adc_window_sample_count = rf_input->sample_count;
        snapshot.adc_clipped_sample_count = rf_input->clipped_sample_count;
        snapshot.adc_clipping_percent = rf_input->clipping_percent;
        snapshot.adc_i_dc = rf_input->i_dc;
        snapshot.adc_q_dc = rf_input->q_dc;
        snapshot.adc_iq_quality_valid = rf_input->iq_quality_valid;
        snapshot.adc_iq_amplitude_imbalance_db = rf_input->amplitude_imbalance_db;
        snapshot.adc_iq_phase_imbalance_deg = rf_input->phase_imbalance_deg;
        snapshot.adc_iq_correlation = rf_input->iq_correlation;
        memcpy(snapshot.adc_i_histogram,
               rf_input->i_histogram,
               sizeof(snapshot.adc_i_histogram));
        memcpy(snapshot.adc_q_histogram,
               rf_input->q_histogram,
               sizeof(snapshot.adc_q_histogram));
    }
    snapshot.device_gain_valid = 1;
    snapshot.device_gain_db = stream_config->gain_db;
    snapshot.agc_enabled = config->agc_enabled != 0;
    snapshot.device_bandwidth_hz = stream_config->bandwidth_hz;
    snapshot.calibration_status = DAB_RF_CALIBRATION_NO_PROFILE;
    if (driver != 0) {
        snprintf(snapshot.device_driver,
                 sizeof(snapshot.device_driver),
                 "%s",
                 driver);
    }
    if (driver != 0 && strcmp(driver, "sdrplay") == 0 && sdrplay_config != 0) {
        snapshot.device_if_mode = (uint8_t)sdrplay_config->if_mode;
        snapshot.device_antenna = (uint8_t)sdrplay_config->antenna;
        snapshot.lna_state_valid = 1;
        snapshot.lna_state = sdrplay_config->lna_state;
        snapshot.if_gain_reduction_valid = 1;
        snapshot.if_gain_reduction_db = stream_config->gain_db;
        if (dab_sdrplay_stream_get_gain_diagnostics(stream,
                                                    &gain_diagnostics) ==
            DAB_SDR_STATUS_OK) {
            snapshot.applied_gain_valid =
                gain_diagnostics.valid && gain_diagnostics.applied;
            snapshot.applied_system_gain_valid =
                gain_diagnostics.system_gain_valid;
            snapshot.applied_system_gain_db = gain_diagnostics.system_gain_db;
            snapshot.gain_applied_sample_index =
                gain_diagnostics.applied_sample_index;
            snapshot.gain_change_generation =
                gain_diagnostics.change_generation;
            snapshot.lna_state = gain_diagnostics.lna_state;
            snapshot.if_gain_reduction_db =
                gain_diagnostics.gain_reduction_db;
            snapshot.device_hardware_version =
                gain_diagnostics.hardware_version;
            snapshot.device_api_version = gain_diagnostics.api_version;
            snprintf(snapshot.device_serial,
                     sizeof(snapshot.device_serial),
                     "%s",
                     gain_diagnostics.serial);
            if (gain_diagnostics.system_gain_valid) {
                snapshot.device_gain_valid = 1;
                snapshot.device_gain_db =
                    (int)lroundf(gain_diagnostics.system_gain_db);
            }
        }
    }
    if (dab_sdr_stream_get_diagnostics(stream, &diagnostics) ==
        DAB_SDR_STATUS_OK) {
        snapshot.input_queue_depth = diagnostics.queue_depth;
        snapshot.input_queue_high_watermark = diagnostics.queue_high_watermark;
        snapshot.input_queue_capacity = diagnostics.queue_capacity;
        snapshot.dropped_blocks = diagnostics.dropped_blocks;
    }
    snapshot.input_block_interval_ns = input_block_interval_ns;
    snapshot.processing_latency_ns = processing_latency_ns;
    snapshot.processing_late_count = processing_late_count;
    if (sync_diagnostics != 0) {
        const uint64_t now_ns = dab_time_monotonic_ns();
        snapshot.sync_acquisition_time_valid =
            sync_diagnostics->last_acquisition_duration_ns != 0u;
        snapshot.sync_acquisition_time_ms =
            (float)((double)sync_diagnostics->last_acquisition_duration_ns / 1000000.0);
        snapshot.sync_loss_count = sync_diagnostics->loss_count;
        snapshot.sync_reacquisition_count = sync_diagnostics->reacquisition_count;
        if (sync != 0 && sync->state.locked != 0 &&
            sync_diagnostics->lock_started_ns != 0u &&
            now_ns >= sync_diagnostics->lock_started_ns) {
            snapshot.sync_lock_duration_ns = now_ns - sync_diagnostics->lock_started_ns;
        }
    }
    return config->snapshot(&snapshot, config->snapshot_user);
}

static int receive_emit_catalog(const dab_receive_config_t *config,
                                dab_receive_catalog_t *current,
                                dab_receive_catalog_t *candidate,
                                uint64_t *sequence,
                                uint32_t fic_frames_seen,
                                uint64_t timestamp_ns,
                                uint64_t frequency_hz,
                                const dab_fic_database_t *database) {
    if (config == 0 || config->catalog == 0 || current == 0 || candidate == 0 ||
        sequence == 0 || database == 0) {
        return 0;
    }

    if (fic_frames_seen < 24u) {
        return 0;
    }

    dab_receive_catalog_build(candidate,
                              *sequence + 1u,
                              timestamp_ns,
                              frequency_hz,
                              database);
    if (candidate->ensemble_id == 0u || candidate->service_count == 0u) {
        return 0;
    }
    if (dab_receive_catalog_is_regression(current, candidate)) {
        return 0;
    }
    if (dab_receive_catalog_content_equal(current, candidate)) {
        return 0;
    }
    if (config->catalog(candidate, config->catalog_user) != 0) {
        return -1;
    }

    *sequence = candidate->sequence;
    memcpy(current, candidate, sizeof(*current));
    return 0;
}
#endif

static int env_enabled(const char *name, int fallback) {
    const char *value = getenv(name);

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    return strcmp(value, "0") != 0 &&
           strcmp(value, "false") != 0 &&
           strcmp(value, "False") != 0 &&
           strcmp(value, "off") != 0 &&
           strcmp(value, "OFF") != 0;
}

static void on_signal_stop(int signum) {
    (void)signum;
    g_stop_requested = 1;
}

static void publish_playback_status(const dab_sync_t *sync) {
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
    if (sync == 0) {
        dab_gui_embedded_audio_status_reset();
        return;
    }

    dab_gui_embedded_audio_status_update(sync->state.locked,
                                         sync->state.receiver_snr_valid,
                                         sync->state.receiver_snr_db,
                                         sync->state.spectrum_cn_valid,
                                         sync->state.spectrum_cn_db,
                                         sync->state.rf_level_valid,
                                         sync->state.rf_level_dbfs,
                                         sync->state.prs_score);
#else
    (void)sync;
#endif
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s --freq <hz> [--agc on|off] [--sid <sid>] [--debug on|off]\n"
            "       %s -f <hz> [-a on|off] [-s <sid>] [-d on|off]\n",
            argv0 != 0 ? argv0 : "dab_sdrplay_audio",
            argv0 != 0 ? argv0 : "dab_sdrplay_audio");
}

static int parse_u64_arg(const char *value, uint64_t *out) {
    char *end = 0;
    unsigned long long parsed;

    if (value == 0 || out == 0) {
        return -1;
    }
    parsed = strtoull(value, &end, 10);
    if (end == value || (end != 0 && *end != '\0')) {
        return -1;
    }
    *out = (uint64_t)parsed;
    return 0;
}

static int parse_agc_arg(const char *value, dab_sdrplay_gain_mode_t *mode) {
    if (value == 0 || mode == 0) {
        return -1;
    }
    if (strcmp(value, "on") == 0 || strcmp(value, "auto") == 0 || strcmp(value, "1") == 0) {
        *mode = DAB_SDRPLAY_GAIN_MODE_AUTO;
        return 0;
    }
    if (strcmp(value, "off") == 0 || strcmp(value, "manual") == 0 || strcmp(value, "0") == 0) {
        *mode = DAB_SDRPLAY_GAIN_MODE_MANUAL;
        return 0;
    }
    return -1;
}

static int parse_u32_base0_arg(const char *value, uint32_t *out) {
    char *end = 0;
    unsigned long parsed;

    if (value == 0 || out == 0) {
        return -1;
    }
    parsed = strtoul(value, &end, 0);
    if (end == value || (end != 0 && *end != '\0')) {
        return -1;
    }
    *out = (uint32_t)parsed;
    return 0;
}

static int parse_on_off_arg(const char *value, int *enabled) {
    if (value == 0 || enabled == 0) {
        return -1;
    }
    if (strcmp(value, "on") == 0 || strcmp(value, "1") == 0 || strcmp(value, "true") == 0) {
        *enabled = 1;
        return 0;
    }
    if (strcmp(value, "off") == 0 || strcmp(value, "0") == 0 || strcmp(value, "false") == 0) {
        *enabled = 0;
        return 0;
    }
    return -1;
}

#define DAB_DEBUG_LOG(...)              \
    do {                                \
        if (g_debug_logs != 0) {        \
            printf(__VA_ARGS__);        \
        }                               \
    } while (0)

static const dab_msc_decoded_component_t *find_selected_audio_component(const dab_msc_state_t *msc,
                                                                        uint32_t sid) {
    const dab_msc_decoded_component_t *component;
    uint32_t i;

    if (msc == 0) {
        return 0;
    }

    component = dab_msc_find_primary_decoded_component(msc, sid);
    if (component != 0 && dab_msc_component_kind(component->tmid) == DAB_MSC_COMPONENT_STREAM_AUDIO) {
        return component;
    }

    for (i = 0u; i < msc->decoded_component_count; ++i) {
        const dab_msc_decoded_component_t *candidate = &msc->decoded_components[i];

        if (candidate->used != 0u &&
            candidate->sid == sid &&
            dab_msc_component_kind(candidate->tmid) == DAB_MSC_COMPONENT_STREAM_AUDIO) {
            return candidate;
        }
    }

    return 0;
}

static const dab_msc_decoded_component_t *find_first_audio_component(const dab_msc_state_t *msc) {
    uint32_t i;

    if (msc == 0) {
        return 0;
    }

    for (i = 0u; i < msc->decoded_component_count; ++i) {
        const dab_msc_decoded_component_t *candidate = &msc->decoded_components[i];

        if (candidate->used != 0u &&
            candidate->primary != 0u &&
            dab_msc_component_kind(candidate->tmid) == DAB_MSC_COMPONENT_STREAM_AUDIO) {
            return candidate;
        }
    }

    for (i = 0u; i < msc->decoded_component_count; ++i) {
        const dab_msc_decoded_component_t *candidate = &msc->decoded_components[i];

        if (candidate->used != 0u &&
            dab_msc_component_kind(candidate->tmid) == DAB_MSC_COMPONENT_STREAM_AUDIO) {
            return candidate;
        }
    }

    return 0;
}

static void reset_runtime_state(dab_null_detect_t *detector,
                                dab_sync_t *sync,
                                dab_ofdm_t *ofdm,
                                dab_tframe_t *tframe,
                                dab_fic_state_t *fic,
                                dab_msc_state_t *msc,
                                history_buffer_t *history,
                                pending_candidate_t *pending,
                                uint64_t *last_predicted_fft_start,
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
                                dab_audio_playback_t *audio,
#else
                                void *audio,
#endif
                                int audio_debug_enabled,
                                uint32_t *announced_audio_sid) {
    if (detector != 0) {
        dab_null_detect_reset(detector);
    }
    if (sync != 0) {
        dab_sync_reset(sync);
        publish_playback_status(sync);
    }
    if (ofdm != 0) {
        dab_ofdm_reset(ofdm);
    }
    if (tframe != 0) {
        dab_tframe_reset(tframe);
    }
    if (fic != 0) {
        dab_fic_reset(fic);
    }
    if (msc != 0) {
        dab_msc_reset(msc);
    }
    if (history != 0) {
        dab_sample_history_clear(history);
    }
    if (pending != 0) {
        *pending = (pending_candidate_t){0};
    }
    if (last_predicted_fft_start != 0) {
        *last_predicted_fft_start = 0u;
    }
    if (announced_audio_sid != 0) {
        *announced_audio_sid = 0u;
    }
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
    if (audio != 0) {
        dab_audio_playback_close(audio);
        audio->debug_enabled = (uint8_t)(audio_debug_enabled != 0);
    }
#else
    (void)audio;
    (void)audio_debug_enabled;
#endif
}

static uint32_t fic_repo_valid_subchannel_count(const dab_fic_database_t *db) {
    uint32_t i;
    uint32_t count = 0u;

    if (db == 0) {
        return 0u;
    }
    for (i = 0u; i < DAB_FIC_MAX_SUBCHANNELS; ++i) {
        if (db->subchannels[i].valid != 0u) {
            count++;
        }
    }
    return count;
}

static const dab_fic_label_t *fic_repo_find_label(const dab_fic_database_t *db,
                                                  dab_fic_label_scope_t scope,
                                                  uint8_t is_programme,
                                                  uint32_t sid,
                                                  uint16_t eid,
                                                  uint8_t scids) {
    uint16_t i;

    if (db == 0) {
        return 0;
    }
    for (i = 0u; i < db->label_count; ++i) {
        const dab_fic_label_t *label = &db->labels[i];

        if (label->used == 0u || label->scope != scope) {
            continue;
        }
        if (scope == DAB_FIC_LABEL_SCOPE_ENSEMBLE && label->eid == eid) {
            return label;
        }
        if (scope == DAB_FIC_LABEL_SCOPE_SERVICE &&
            label->is_programme == is_programme &&
            label->sid == sid) {
            return label;
        }
        if (scope == DAB_FIC_LABEL_SCOPE_COMPONENT &&
            label->is_programme == is_programme &&
            label->sid == sid &&
            label->scids == scids) {
            return label;
        }
    }
    return 0;
}

static void print_fic_repo_summary(const dab_fic_repo_t *repo) {
    const dab_fic_database_t *db;
    const dab_fic_label_t *ensemble_label;
    uint32_t subchannel_count;
    uint32_t subchid;
    uint16_t service_index;

    if (repo == 0) {
        return;
    }
    db = &repo->current;
    subchannel_count = fic_repo_valid_subchannel_count(db);
    ensemble_label = fic_repo_find_label(db,
                                         DAB_FIC_LABEL_SCOPE_ENSEMBLE,
                                         0u,
                                         0u,
                                         db->eid,
                                         0u);

    printf("fic_repo eid=0x%04x subchannels=%u services=%u labels=%u",
           db->eid,
           subchannel_count,
           db->service_count,
           db->label_count);
    if (ensemble_label != 0 && ensemble_label->text[0] != '\0') {
        printf(" ensemble_label=\"%s\"", ensemble_label->text);
    }
    printf("\n");

    for (subchid = 0u; subchid < DAB_FIC_MAX_SUBCHANNELS; ++subchid) {
        const dab_fic_subchannel_t *subchannel = &db->subchannels[subchid];

        if (subchannel->valid == 0u) {
            continue;
        }
        if (subchannel->protection_kind == DAB_FIC_PROTECTION_UEP) {
            printf(" fic_subch id=%u start_cu=%u kind=UEP table=%u index=%u\n",
                   subchannel->subchid,
                   subchannel->start_cu,
                   subchannel->table_switch,
                   subchannel->protection_index);
        } else {
            printf(" fic_subch id=%u start_cu=%u kind=EEP option=%u level=%u size_cu=%u\n",
                   subchannel->subchid,
                   subchannel->start_cu,
                   subchannel->protection_option,
                   subchannel->protection_level,
                   subchannel->size_cu);
        }
    }

    for (service_index = 0u; service_index < db->service_count; ++service_index) {
        const dab_fic_service_t *service = &db->services[service_index];
        const dab_fic_label_t *service_label =
            fic_repo_find_label(db,
                                DAB_FIC_LABEL_SCOPE_SERVICE,
                                service->is_programme,
                                service->sid,
                                0u,
                                0u);

        if (service->component_count > 0u) {
            const dab_fic_service_component_t *component = &service->components[0];
            printf(" fic_service sid=0x%0*x programme=%u caid=%u comps=%u label=\"%s\" first_comp=(tmid=%u type=%u",
                   service->is_programme != 0u ? 4 : 8,
                   service->sid,
                   service->is_programme,
                   service->caid,
                   service->component_count,
                   service_label != 0 ? service_label->text : "",
                   component->tmid,
                   component->sc_type);
            if (component->has_subchid != 0u) {
                printf(" subch=%u", component->subchid);
            }
            printf(")\n");
        } else {
            printf(" fic_service sid=0x%0*x programme=%u caid=%u comps=0 label=\"%s\"\n",
                   service->is_programme != 0u ? 4 : 8,
                   service->sid,
                   service->is_programme,
                   service->caid,
                   service_label != 0 ? service_label->text : "");
        }
    }
}

static uint64_t apply_prs_fine_timing(uint64_t fft_start_sample,
                                      float fine_timing_error_samples,
                                      float max_abs_timing_error_samples,
                                      float *applied_timing_error_samples) {
    const float abs_timing = fabsf(fine_timing_error_samples);

    if (applied_timing_error_samples != 0) {
        *applied_timing_error_samples = 0.0f;
    }
    if (!(abs_timing > 0.0f) || abs_timing > max_abs_timing_error_samples) {
        return fft_start_sample;
    }

    {
        const int32_t correction = (int32_t)lroundf(fine_timing_error_samples);

        if (correction == 0) {
            return fft_start_sample;
        }
        if (applied_timing_error_samples != 0) {
            *applied_timing_error_samples = (float)correction;
        }
        if (correction < 0) {
            return fft_start_sample + (uint64_t)(-correction);
        }
        if (fft_start_sample < (uint64_t)correction) {
            *applied_timing_error_samples = 0.0f;
            return fft_start_sample;
        }
        return fft_start_sample - (uint64_t)correction;
    }
}

static int append_fft_gnuplot_frame(FILE *fp,
                                    uint32_t frame_index,
                                    const char *kind,
                                    uint64_t fft_start_sample,
                                    const float *carrier_i,
                                    const float *carrier_q,
                                    uint32_t carrier_count) {
    uint32_t carrier;

    if (fp == 0 || carrier_i == 0 || carrier_q == 0 || carrier_count == 0u) {
        return -1;
    }

    if (fprintf(fp,
                "# frame=%u kind=%s fft_start_sample=%llu\n",
                frame_index,
                kind != 0 ? kind : "unknown",
                (unsigned long long)fft_start_sample) < 0) {
        return -1;
    }
    for (carrier = 0u; carrier < carrier_count; ++carrier) {
        const float re = carrier_i[carrier];
        const float im = carrier_q[carrier];
        const float mag = sqrtf((re * re) + (im * im));

        if (fprintf(fp, "%u %.9g %.9g %.9g\n", carrier, re, im, mag) < 0) {
            return -1;
        }
    }
    if (fputs("\n\n", fp) == EOF) {
        return -1;
    }
    return fflush(fp) == 0 ? 0 : -1;
}

static void phase_correct_prs_for_plot(const dab_ofdm_t *ofdm,
                                       const float *carrier_i,
                                       const float *carrier_q,
                                       float *out_i,
                                       float *out_q) {
    double corr_re = 0.0;
    double corr_im = 0.0;
    float rot_re;
    float rot_im;
    uint32_t carrier;

    if (ofdm == 0 || carrier_i == 0 || carrier_q == 0 || out_i == 0 || out_q == 0) {
        return;
    }

    for (carrier = 0u; carrier < DAB_MODE_I_ACTIVE_CARRIERS; ++carrier) {
        if (carrier == DAB_MODE_I_ACTIVE_CARRIER_HALF) {
            continue;
        }
        corr_re += ((double)carrier_i[carrier] * (double)ofdm->prs_ref_i[carrier]) +
                   ((double)carrier_q[carrier] * (double)ofdm->prs_ref_q[carrier]);
        corr_im += ((double)carrier_q[carrier] * (double)ofdm->prs_ref_i[carrier]) -
                   ((double)carrier_i[carrier] * (double)ofdm->prs_ref_q[carrier]);
    }

    if (corr_re == 0.0 && corr_im == 0.0) {
        memcpy(out_i, carrier_i, sizeof(*out_i) * DAB_MODE_I_ACTIVE_CARRIERS);
        memcpy(out_q, carrier_q, sizeof(*out_q) * DAB_MODE_I_ACTIVE_CARRIERS);
        return;
    }

    {
        const float phase = atan2f((float)corr_im, (float)corr_re);
        rot_re = cosf(-phase);
        rot_im = sinf(-phase);
    }

    for (carrier = 0u; carrier < DAB_MODE_I_ACTIVE_CARRIERS; ++carrier) {
        const float re = carrier_i[carrier];
        const float im = carrier_q[carrier];

        out_i[carrier] = (re * rot_re) - (im * rot_im);
        out_q[carrier] = (re * rot_im) + (im * rot_re);
    }
    out_i[DAB_MODE_I_ACTIVE_CARRIER_HALF] = 0.0f;
    out_q[DAB_MODE_I_ACTIVE_CARRIER_HALF] = 0.0f;
}

static float decision_directed_phase_error_deg(const float *re, const float *im, uint32_t count) {
    double corr_re = 0.0;
    double corr_im = 0.0;
    uint32_t i;

    if (re == 0 || im == 0 || count == 0u) {
        return 0.0f;
    }

    for (i = 0u; i < count; ++i) {
        const float dec_re = re[i] >= 0.0f ? 1.0f : -1.0f;
        const float dec_im = im[i] >= 0.0f ? 1.0f : -1.0f;

        corr_re += ((double)re[i] * (double)dec_re) + ((double)im[i] * (double)dec_im);
        corr_im += ((double)im[i] * (double)dec_re) - ((double)re[i] * (double)dec_im);
    }

    if (corr_re == 0.0 && corr_im == 0.0) {
        return 0.0f;
    }

    return (float)(atan2(corr_im, corr_re) * (180.0 / 3.14159265358979323846));
}

static void rotate_complex_f32(float *re, float *im, uint32_t count, float phase_deg) {
    const float phase_rad = phase_deg * (float)(3.14159265358979323846 / 180.0);
    const float rot_re = cosf(phase_rad);
    const float rot_im = sinf(phase_rad);
    uint32_t i;

    if (re == 0 || im == 0) {
        return;
    }

    for (i = 0u; i < count; ++i) {
        const float in_re = re[i];
        const float in_im = im[i];
        re[i] = (in_re * rot_re) - (in_im * rot_im);
        im[i] = (in_re * rot_im) + (in_im * rot_re);
    }
}

static void init_predicted_candidate(const dab_prs_acquire_t *acquire,
                                     const dab_sync_t *sync,
                                     dab_prs_candidate_t *candidate) {
    uint64_t prs_fft_start_sample;

    if (acquire == 0 || sync == 0 || candidate == 0) {
        return;
    }

    prs_fft_start_sample = dab_sync_predict_next_frame_start(sync);
    candidate->prs_fft_start_sample = prs_fft_start_sample;
    candidate->prs_symbol_start_sample = prs_fft_start_sample - acquire->config.guard_samples;
    candidate->null_start_sample = candidate->prs_symbol_start_sample - acquire->config.null_samples;
    candidate->timing_search_start_offset = sync->config.track_timing_window_samples / 2u;
    candidate->timing_search_length = sync->config.track_timing_window_samples;
}

static unsigned int env_u32(const char *name, unsigned int fallback) {
    const char *value = getenv(name);
    char *end = 0;
    unsigned long parsed;

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    parsed = strtoul(value, &end, 10);
    if (end == value || *end != '\0') {
        return fallback;
    }
    return (unsigned int)parsed;
}

static int env_i32(const char *name, int fallback) {
    const char *value = getenv(name);
    char *end = 0;
    long parsed;

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    parsed = strtol(value, &end, 10);
    if (end == value || *end != '\0') {
        return fallback;
    }
    return (int)parsed;
}

static unsigned long long env_u64(const char *name, unsigned long long fallback) {
    const char *value = getenv(name);
    char *end = 0;
    unsigned long long parsed;

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    parsed = strtoull(value, &end, 10);
    if (end == value || *end != '\0') {
        return fallback;
    }
    return parsed;
}

static float env_f32(const char *name, float fallback) {
    const char *value = getenv(name);
    char *end = 0;
    float parsed;

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    parsed = strtof(value, &end);
    if (end == value || *end != '\0') {
        return fallback;
    }
    return parsed;
}

static dab_sdrplay_gain_mode_t env_gain_mode(const char *name, dab_sdrplay_gain_mode_t fallback) {
    const char *value = getenv(name);

    if (value == 0 || value[0] == '\0') {
        return fallback;
    }
    if (strcmp(value, "auto") == 0) {
        return DAB_SDRPLAY_GAIN_MODE_AUTO;
    }
    if (strcmp(value, "manual") == 0) {
        return DAB_SDRPLAY_GAIN_MODE_MANUAL;
    }
    return fallback;
}

static int write_binary_file(const char *path, const void *data, size_t size) {
    FILE *fp;

    if (path == 0 || path[0] == '\0' || data == 0) {
        return -1;
    }

    fp = fopen(path, "wb");
    if (fp == 0) {
        return -1;
    }
    if (fwrite(data, 1u, size, fp) != size) {
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

static int append_ref_samples_file(FILE *fp,
                                   float **scratch_iq,
                                   uint32_t *scratch_capacity_samples,
                                   const dab_sdr_block_view_t *block) {
    uint32_t i;

    if (fp == 0 || scratch_iq == 0 || scratch_capacity_samples == 0 || block == 0 ||
        block->iq_interleaved == 0) {
        return -1;
    }

    if (*scratch_capacity_samples < block->sample_count) {
        float *next = (float *)realloc(*scratch_iq, sizeof(float) * 2u * block->sample_count);
        if (next == 0) {
            return -1;
        }
        *scratch_iq = next;
        *scratch_capacity_samples = block->sample_count;
    }

    for (i = 0u; i < block->sample_count; ++i) {
        (*scratch_iq)[2u * i] = (float)block->iq_interleaved[2u * i];
        (*scratch_iq)[2u * i + 1u] = (float)block->iq_interleaved[2u * i + 1u];
    }

    return fwrite(*scratch_iq, sizeof(float) * 2u, block->sample_count, fp) == block->sample_count ? 0 : -1;
}

static int history_init(history_buffer_t *history, uint32_t capacity_samples) {
    return dab_sample_history_init(history, capacity_samples);
}

static void history_destroy(history_buffer_t *history) {
    dab_sample_history_destroy(history);
}

static void history_append(history_buffer_t *history, const dab_sdr_block_view_t *block) {
    (void)dab_sample_history_append(history, block);
}

static dab_sdr_block_view_t history_view(const history_buffer_t *history) {
    return dab_sample_history_view(history);
}

static int history_contains_sample_range(const history_buffer_t *history,
                                         uint64_t start_sample,
                                         uint64_t end_sample) {
    return dab_sample_history_contains_range(history, start_sample, end_sample);
}

#if defined(DAB_RECEIVE_NO_MAIN)
int dab_receive_service(const dab_receive_config_t *receive_config,
                        dab_receive_callback_t receive_callback,
                        void *receive_user) {
    const char *driver = receive_config != 0 ? receive_config->driver : 0;
    const uint32_t stream_watchdog_timeout_ms = receive_config != 0
        ? receive_config->stream_watchdog_timeout_ms
        : 1500u;
    const uint32_t decoder_watchdog_timeout_ms = receive_config != 0
        ? receive_config->decoder_watchdog_timeout_ms
        : 1500u;
#else
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
int dab_receiver_session_run_embedded(int argc, char **argv, dab_sdrplay_antenna_t antenna) {
#else
int dab_receiver_session_run(int argc, char **argv) {
#endif
    const char *driver = getenv("DAB_SDR_BACKEND");
    const uint32_t stream_watchdog_timeout_ms =
        env_u32("DAB_STREAM_WATCHDOG_TIMEOUT_MS", 1500u);
#endif
    dab_sdr_open_params_t params = {"sdrplay", NULL, NULL};
    dab_sdr_device_t *device = 0;
    dab_sdr_stream_t *stream = 0;
    dab_stream_config_t stream_config;
    dab_sdrplay_config_t sdrplay_config;
    dab_rtlsdr_config_t rtlsdr_config;
    dab_null_detect_t detector;
    dab_null_detect_config_t detector_config;
    dab_prs_acquire_t acquire;
    dab_prs_acquire_config_t acquire_config;
    dab_prs_score_t cp_score;
    dab_prs_score_config_t score_config;
    dab_prs_fft_t fft;
    dab_prs_fft_config_t fft_config;
    dab_ofdm_t ofdm;
    dab_ofdm_config_t ofdm_config;
    dab_sync_t sync;
    dab_sync_config_t sync_config;
    dab_tframe_t tframe;
    dab_tframe_buffers_t tframe_buffers;
    dab_fic_state_t fic;
    dab_msc_state_t msc;
    history_buffer_t history = {0};
    pending_candidate_t pending = {0};
    dab_sdr_block_view_t src_block;
    dab_null_event_t event;
    const dab_simd_ops_t *simd_ops = dab_simd_get_ops();
    float *fft_i = 0;
    float *fft_q = 0;
    float *active_i = 0;
    float *active_q = 0;
    float *raw_active_i = 0;
    float *raw_active_q = 0;
    float *prev_active_i = 0;
    float *prev_active_q = 0;
    float *diff_i = 0;
    float *diff_q = 0;
    float *deintl_i = 0;
    float *deintl_q = 0;
    int8_t *soft_a = 0;
    int8_t *soft_b = 0;
    int8_t *fic_softbits = 0;
    int8_t *msc_softbits = 0;
    int8_t *frame_softbits = 0;
    uint64_t blocks_read = 0u;
    unsigned int dropped_blocks = 0u;
    dab_prs_rf_input_metrics_t rf_input_metrics = {0};
    uint64_t previous_input_block_timestamp_ns = 0u;
    uint64_t input_block_interval_ns = 0u;
#if defined(DAB_RECEIVE_NO_MAIN)
    uint64_t processing_latency_ns = 0u;
    uint32_t processing_late_count = 0u;
#endif
    uint64_t last_predicted_fft_start = 0u;
    float ref_threshold = env_f32("DAB_SYNC_PROBE_REF_SCORE_THRESHOLD", 0.10f);
    float prs_fine_timing_limit = env_f32("DAB_SYNC_PROBE_PRS_FINE_TIMING_LIMIT", 32.0f);
    int apply_data_cpe_correction = env_i32("DAB_SYNC_PROBE_APPLY_DATA_CPE_CORRECTION", 0);
    int audio_debug_enabled = env_i32("DAB_SDRPLAY_AUDIO_DEBUG", 0);
    int debug_logs_enabled = env_i32("DAB_SDRPLAY_AUDIO_DEBUG_LOGS", 1);
    int receiver_metrics_enabled = env_enabled("DAB_GUI_SHOW_RECEIVER", 0);
    const char *dump_ref_samples_path = getenv("DAB_SYNC_PROBE_DUMP_REF_SAMPLES_PATH");
    const char *dump_fic_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_PATH");
    const char *dump_fic_symbols_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_SYMBOLS_PATH");
    const char *dump_fic_carriers_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_CARRIERS_PATH");
    const char *dump_fic_diff_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_DIFF_PATH");
    const char *dump_fic_active_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_ACTIVE_PATH");
    const char *dump_fic_raw_active_path = getenv("DAB_SYNC_PROBE_DUMP_FIC_RAW_ACTIVE_PATH");
    const char *dump_prs_fft_path = getenv("DAB_SYNC_PROBE_DUMP_PRS_FFT_PATH");
    const char *dump_prs_fft_gnuplot_path = getenv("DAB_SYNC_PROBE_DUMP_PRS_FFT_GNUPLOT_PATH");
    int fic_dump_written = 0;
    int fic_symbols_dump_written = 0;
    int fic_carriers_dump_written = 0;
    int fic_diff_dump_written = 0;
    int fic_active_dump_written = 0;
    int fic_raw_active_dump_written = 0;
    int prs_fft_dump_written = 0;
    fic_symbol_dump_t fic_symbol_dump = { { 'D', 'A', 'B', 'F', 'I', 'C', '1', '\0' }, DAB_TFRAME_FIC_SYMBOLS, {{{0}}} };
    fic_carrier_dump_t fic_carrier_dump = { { 'D', 'A', 'B', 'F', 'I', 'C', '2', '\0' }, DAB_TFRAME_FIC_SYMBOLS, {{{0}}} };
    fic_diff_dump_t fic_diff_dump = { { 'D', 'A', 'B', 'F', 'I', 'C', '3', '\0' }, DAB_TFRAME_FIC_SYMBOLS, {{{0}}} };
    fic_active_dump_t fic_active_dump = { { 'D', 'A', 'B', 'F', 'I', 'C', '4', '\0' }, DAB_TFRAME_FIC_SYMBOLS + 1u, {{{0}}} };
    fic_raw_active_dump_t fic_raw_active_dump = { { 'D', 'A', 'B', 'F', 'I', 'C', '5', '\0' }, DAB_TFRAME_FIC_SYMBOLS + 1u, {{{0}}} };
    prs_fft_dump_t prs_fft_dump = { { 'D', 'A', 'B', 'P', 'R', 'S', 'F', '\0' }, 2048u, {{0}} };
    FILE *ref_samples_fp = 0;
    FILE *prs_fft_gnuplot_fp = 0;
    float *ref_samples_scratch = 0;
    uint32_t ref_samples_scratch_capacity = 0u;
    uint32_t prs_fft_gnuplot_frame = 0u;
    uint32_t selected_audio_sid = 0u;
    uint32_t announced_audio_sid = 0u;
    uint8_t selected_audio_sid_valid = 0u;
    uint8_t freq_set = 0u;
    uint8_t prev_locked = 0u;
    uint8_t reacquire_report_pending = 0u;
    uint8_t playing_reported = 0u;
    uint8_t waiting_for_audio_reported = 0u;
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
    uint64_t last_logo_generation = 0u;
#endif
#if defined(DAB_RECEIVE_NO_MAIN)
    uint64_t last_receive_generation = 0u;
    dab_receive_audio_format_state_t audio_format_state = {0};
    uint64_t snapshot_sequence = 0u;
    uint8_t selected_sid_fallback_reported = 0u;
    uint8_t lock_reported = 0u;
    uint8_t snapshot_pending = 0u;
    uint64_t decoder_watchdog_samples = 0u;
    uint64_t samples_since_decoder_progress = 0u;
    uint8_t decoder_progress_seen = 0u;
    receive_sync_diagnostics_t sync_diagnostics = {0};
    dab_receive_measurement_state_t *measurement_state = 0;
    uint64_t measurement_sequence = 0u;
    uint64_t measurement_frame_start_sample = 0u;
    uint8_t measurement_pending = 0u;
    dab_receive_catalog_t *catalog_current = 0;
    dab_receive_catalog_t *catalog_candidate = 0;
    uint64_t catalog_sequence = 0u;
#endif
    uint64_t audio_timeout_samples = 0u;
    uint64_t samples_since_audio = 0u;
    uint64_t last_audio_frame_start_sample = 0u;
    uint64_t last_audio_blocks_read = 0u;
    uint32_t last_audio_fic_frames_seen = 0u;
    uint32_t last_audio_msc_frames_seen = 0u;
    uint32_t last_audio_tframe_symbol_index = 0u;
#if defined(DAB_RECEIVE_NO_MAIN)
    const int audio_recovery_enabled = 0;
#else
    const int audio_recovery_enabled = 1;
#endif
    int rc = 1;
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
    dab_audio_playback_t audio = {0};
    audio.debug_enabled = (uint8_t)(audio_debug_enabled != 0);
#else
    void *audio = 0;
#endif

#if defined(DAB_RECEIVE_NO_MAIN)
    if (receive_config == 0 || receive_config->frequency_hz == 0u) {
        return 2;
    }
    if (receive_config->snapshot != 0 || receive_config->measurement != 0) {
        receiver_metrics_enabled = 1;
    }
#elif !defined(DAB_RECEIVER_SESSION_EMBEDDED)
    if (signal(SIGINT, on_signal_stop) == SIG_ERR || signal(SIGTERM, on_signal_stop) == SIG_ERR) {
        fprintf(stderr, "signal handler install failed\n");
        return 2;
    }
#endif

    if (driver != 0 && strcmp(driver, "rtlsdr") == 0) {
        params.driver = "rtlsdr";
    }

    dab_sdrplay_default_config(&sdrplay_config);
    sdrplay_config.gain_mode = env_gain_mode("DAB_SYNC_PROBE_GAIN_MODE", DAB_SDRPLAY_GAIN_MODE_MANUAL);
    sdrplay_config.if_mode = DAB_SDRPLAY_IF_MODE_ZERO_IF;
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
    sdrplay_config.antenna = antenna;
#else
    sdrplay_config.antenna = DAB_SDRPLAY_ANTENNA_A;
#endif
    sdrplay_config.lna_state = (unsigned char)env_u32("DAB_SYNC_PROBE_LNA_STATE", 0u);
    sdrplay_config.if_gain_db = env_i32("DAB_SYNC_PROBE_IF_GAIN_DB", 0);
    sdrplay_config.bias_tee_enabled = env_i32("DAB_SYNC_PROBE_BIAS_TEE", 0);
    sdrplay_config.ppm_correction = env_i32("DAB_SYNC_PROBE_PPM", 0);
    dab_rtlsdr_default_config(&rtlsdr_config);
    rtlsdr_config.gain_mode = sdrplay_config.gain_mode == DAB_SDRPLAY_GAIN_MODE_AUTO ?
        DAB_RTLSDR_GAIN_MODE_AUTO : DAB_RTLSDR_GAIN_MODE_MANUAL;
    rtlsdr_config.ppm_correction = sdrplay_config.ppm_correction;
    rtlsdr_config.bias_tee_enabled = sdrplay_config.bias_tee_enabled;

    stream_config.sample_rate = env_u32("DAB_SYNC_PROBE_SAMPLE_RATE", 2048000u);
    stream_config.center_freq_hz = env_u64("DAB_SYNC_PROBE_CENTER_FREQ_HZ", 220352000ull);
    stream_config.bandwidth_hz = env_u32("DAB_SYNC_PROBE_BANDWIDTH_HZ", 1536000u);
    stream_config.gain_db = env_i32("DAB_SYNC_PROBE_GAIN_DB", 40);
    audio_timeout_samples =
        (uint64_t)(env_f32("DAB_SDRPLAY_AUDIO_RESET_TIMEOUT_SECONDS", 2.0f) * (float)stream_config.sample_rate);
    if (audio_timeout_samples == 0u) {
        audio_timeout_samples = (uint64_t)stream_config.sample_rate * 2u;
    }

#if defined(DAB_RECEIVE_NO_MAIN)
    params.driver = receive_config->driver != 0 ? receive_config->driver : "rtlsdr";
    receive_set_real_adapter_requested(params.driver, receive_config->use_real_device);
    stream_config.center_freq_hz = receive_config->frequency_hz;
    stream_config.gain_db = receive_config->gain_db;
    sdrplay_config.gain_mode = receive_config->agc_enabled != 0 ?
        DAB_SDRPLAY_GAIN_MODE_AUTO : DAB_SDRPLAY_GAIN_MODE_MANUAL;
    sdrplay_config.ppm_correction = receive_config->ppm_correction;
    sdrplay_config.bias_tee_enabled = receive_config->bias_tee_enabled;
    rtlsdr_config.gain_mode = receive_config->agc_enabled != 0 ?
        DAB_RTLSDR_GAIN_MODE_AUTO : DAB_RTLSDR_GAIN_MODE_MANUAL;
    rtlsdr_config.ppm_correction = receive_config->ppm_correction;
    rtlsdr_config.bias_tee_enabled = receive_config->bias_tee_enabled;
    rtlsdr_config.android_usb_fd = receive_config->android_usb_fd;
    selected_audio_sid = receive_config->service_id;
    selected_audio_sid_valid = (uint8_t)(receive_config->service_id != 0u);
    decoder_watchdog_samples =
        ((uint64_t)stream_config.sample_rate * decoder_watchdog_timeout_ms + 999u) / 1000u;
    freq_set = 1u;
#else
    {
        int argi;

        for (argi = 1; argi < argc; ++argi) {
            if (strcmp(argv[argi], "--freq") == 0 || strcmp(argv[argi], "-f") == 0) {
                if (argi + 1 >= argc || parse_u64_arg(argv[argi + 1], &stream_config.center_freq_hz) != 0) {
                    print_usage(argv[0]);
                    return 2;
                }
                freq_set = 1u;
                ++argi;
                continue;
            }
            if (strcmp(argv[argi], "--agc") == 0 || strcmp(argv[argi], "-a") == 0) {
                if (argi + 1 >= argc || parse_agc_arg(argv[argi + 1], &sdrplay_config.gain_mode) != 0) {
                    print_usage(argv[0]);
                    return 2;
                }
                rtlsdr_config.gain_mode = sdrplay_config.gain_mode == DAB_SDRPLAY_GAIN_MODE_AUTO ?
                    DAB_RTLSDR_GAIN_MODE_AUTO : DAB_RTLSDR_GAIN_MODE_MANUAL;
                ++argi;
                continue;
            }
            if (strcmp(argv[argi], "--sid") == 0 || strcmp(argv[argi], "-s") == 0) {
                if (argi + 1 >= argc || parse_u32_base0_arg(argv[argi + 1], &selected_audio_sid) != 0) {
                    print_usage(argv[0]);
                    return 2;
                }
                selected_audio_sid_valid = 1u;
                ++argi;
                continue;
            }
            if (strcmp(argv[argi], "--debug") == 0 || strcmp(argv[argi], "-d") == 0) {
                if (argi + 1 >= argc || parse_on_off_arg(argv[argi + 1], &debug_logs_enabled) != 0) {
                    print_usage(argv[0]);
                    return 2;
                }
                ++argi;
                continue;
            }
            if (strcmp(argv[argi], "--help") == 0 || strcmp(argv[argi], "-h") == 0) {
                print_usage(argv[0]);
                return 0;
            }

            print_usage(argv[0]);
            return 2;
        }
    }
#endif
    if (freq_set == 0u) {
#if defined(DAB_RECEIVE_NO_MAIN)
        return 2;
#else
        print_usage(argv[0]);
        return 2;
#endif
    }
    g_debug_logs = debug_logs_enabled != 0 ? 1 : 0;

#if !defined(DAB_HAVE_AUDIO_PLAYBACK) && !defined(DAB_RECEIVE_NO_MAIN)
    fprintf(stderr,
            "dab_sdrplay_audio requires PortAudio and either FDK-AAC or FAAD2 at build time\n");
    return 2;
#endif

    dab_null_detect_default_config(&detector_config);
    detector_config.fast_window_samples = env_u32("DAB_SYNC_PROBE_FAST_WINDOW_SAMPLES", 128u);
    detector_config.slow_window_samples = env_u32("DAB_SYNC_PROBE_SLOW_WINDOW_SAMPLES", 8192u);
    detector_config.sample_decimation = env_u32("DAB_SYNC_PROBE_SAMPLE_DECIMATION", 4u);
    detector_config.enter_ratio_threshold = env_f32("DAB_SYNC_PROBE_ENTER_RATIO_THRESHOLD", 0.35f);
    detector_config.exit_ratio_threshold = env_f32("DAB_SYNC_PROBE_EXIT_RATIO_THRESHOLD", 0.55f);
    detector_config.min_null_samples = env_u32("DAB_SYNC_PROBE_MIN_NULL_SAMPLES", 1800u);
    detector_config.max_null_samples = env_u32("DAB_SYNC_PROBE_MAX_NULL_SAMPLES", 4000u);
    detector_config.startup_ignore_samples = env_u32("DAB_SYNC_PROBE_STARTUP_IGNORE_SAMPLES", 0u);
    detector_config.max_merge_gap_samples = env_u32("DAB_SYNC_PROBE_MAX_MERGE_GAP_SAMPLES", 0u);
    if (dab_null_detect_init(&detector, &detector_config) != 0) {
        fprintf(stderr, "null detector init failed\n");
        return 2;
    }

    dab_prs_acquire_default_config(&acquire_config);
    acquire_config.acquire_window_samples = env_u32("DAB_SYNC_PROBE_ACQUIRE_WINDOW_SAMPLES",
                                                    acquire_config.acquire_window_samples);
    if (dab_prs_acquire_init(&acquire, &acquire_config) != 0) {
        fprintf(stderr, "prs acquire init failed\n");
        return 2;
    }

    dab_prs_score_default_config(&score_config);
    score_config.sample_rate = stream_config.sample_rate;
    score_config.guard_samples = acquire_config.guard_samples;
    score_config.fft_samples = acquire_config.fft_samples;
    if (dab_prs_score_init(&cp_score, &score_config) != 0) {
        fprintf(stderr, "prs score init failed\n");
        return 2;
    }

    dab_prs_fft_default_config(&fft_config);
    fft_config.fft_samples = acquire_config.fft_samples;
    fft_config.sample_rate = stream_config.sample_rate;
    if (dab_prs_fft_init(&fft, &fft_config) != 0) {
        fprintf(stderr, "prs fft init failed\n");
        return 2;
    }

    dab_sync_default_config(&sync_config);
    sync_config.acquire_timing_window_samples = acquire_config.acquire_window_samples;
    sync_config.track_timing_window_samples = env_u32("DAB_SYNC_PROBE_TRACK_WINDOW_SAMPLES",
                                                      sync_config.track_timing_window_samples);
    sync_config.acquire_prs_score_threshold = env_f32("DAB_SYNC_PROBE_ACQUIRE_PRS_SCORE_THRESHOLD",
                                                      ref_threshold);
    sync_config.track_prs_score_threshold = env_f32("DAB_SYNC_PROBE_TRACK_PRS_SCORE_THRESHOLD",
                                                    ref_threshold * 0.8f);
    sync_config.cfo_pi_proportional_gain = env_f32("DAB_SYNC_PROBE_CFO_PI_KP",
                                                   sync_config.cfo_pi_proportional_gain);
    sync_config.cfo_pi_integral_gain = env_f32("DAB_SYNC_PROBE_CFO_PI_KI",
                                               sync_config.cfo_pi_integral_gain);
    sync_config.cfo_pi_integral_limit_hz = env_f32("DAB_SYNC_PROBE_CFO_PI_I_LIMIT_HZ",
                                                   sync_config.cfo_pi_integral_limit_hz);
    if (dab_sync_init(&sync, &sync_config) != 0) {
        fprintf(stderr, "sync init failed\n");
        return 2;
    }
    if (dab_fic_init(&fic) != 0) {
        fprintf(stderr, "fic/msc init failed\n");
        return 2;
    }
    if (dab_msc_init(&msc) != 0) {
        fprintf(stderr, "fic/msc init failed\n");
        dab_fic_destroy(&fic);
        return 2;
    }
    if (selected_audio_sid_valid != 0u) {
        dab_msc_set_service_filter(&msc, selected_audio_sid);
    }

    dab_ofdm_default_config(&ofdm_config);
    if (dab_ofdm_init(&ofdm, &ofdm_config) != 0) {
        fprintf(stderr, "ofdm init failed\n");
        dab_fic_destroy(&fic);
        return 2;
    }

    fft_i = (float *)calloc(acquire_config.fft_samples, sizeof(*fft_i));
    fft_q = (float *)calloc(acquire_config.fft_samples, sizeof(*fft_q));
    active_i = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*active_i));
    active_q = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*active_q));
    raw_active_i = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*raw_active_i));
    raw_active_q = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*raw_active_q));
    prev_active_i = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*prev_active_i));
    prev_active_q = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*prev_active_q));
    diff_i = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*diff_i));
    diff_q = (float *)calloc(DAB_MODE_I_ACTIVE_CARRIERS, sizeof(*diff_q));
    deintl_i = (float *)calloc(DAB_MODE_I_DATA_CARRIERS, sizeof(*deintl_i));
    deintl_q = (float *)calloc(DAB_MODE_I_DATA_CARRIERS, sizeof(*deintl_q));
    soft_a = (int8_t *)calloc(DAB_MODE_I_DATA_CARRIERS, sizeof(*soft_a));
    soft_b = (int8_t *)calloc(DAB_MODE_I_DATA_CARRIERS, sizeof(*soft_b));
    fic_softbits = (int8_t *)calloc(DAB_TFRAME_FIC_SOFTBITS, sizeof(*fic_softbits));
    msc_softbits = (int8_t *)calloc(DAB_TFRAME_MSC_SOFTBITS, sizeof(*msc_softbits));
    frame_softbits = (int8_t *)calloc(DAB_TFRAME_TOTAL_SOFTBITS, sizeof(*frame_softbits));
#if defined(DAB_RECEIVE_NO_MAIN)
    if (receive_config->measurement != 0) {
        measurement_state = (dab_receive_measurement_state_t *)calloc(1u, sizeof(*measurement_state));
    }
    if (receive_config->catalog != 0) {
        catalog_current = (dab_receive_catalog_t *)calloc(1u, sizeof(*catalog_current));
        catalog_candidate = (dab_receive_catalog_t *)calloc(1u, sizeof(*catalog_candidate));
    }
#endif
    if (fft_i == 0 || fft_q == 0 || active_i == 0 || active_q == 0 ||
        raw_active_i == 0 || raw_active_q == 0 ||
        prev_active_i == 0 || prev_active_q == 0 || diff_i == 0 || diff_q == 0 ||
        deintl_i == 0 || deintl_q == 0 || soft_a == 0 || soft_b == 0 ||
        fic_softbits == 0 || msc_softbits == 0 || frame_softbits == 0
#if defined(DAB_RECEIVE_NO_MAIN)
        || (receive_config->measurement != 0 && measurement_state == 0)
        || (receive_config->catalog != 0 &&
            (catalog_current == 0 || catalog_candidate == 0))
#endif
        ) {
        fprintf(stderr, "alloc failed\n");
        goto cleanup;
    }
    ofdm.prev_active_i = prev_active_i;
    ofdm.prev_active_q = prev_active_q;
    tframe_buffers.fic_softbits = fic_softbits;
    tframe_buffers.msc_softbits = msc_softbits;
    tframe_buffers.frame_softbits = frame_softbits;
    if (dab_tframe_init(&tframe, &tframe_buffers) != 0) {
        fprintf(stderr, "tframe init failed\n");
        goto cleanup;
    }

    if (history_init(&history, env_u32("DAB_SYNC_PROBE_HISTORY_SAMPLES", 262144u)) != 0) {
        fprintf(stderr, "history init failed\n");
        goto cleanup;
    }

    if (dump_ref_samples_path != 0 && dump_ref_samples_path[0] != '\0') {
        ref_samples_fp = fopen(dump_ref_samples_path, "wb");
        if (ref_samples_fp == 0) {
            fprintf(stderr, "failed to open ref samples dump: %s\n", dump_ref_samples_path);
            goto cleanup;
        }
    }
    if (dump_prs_fft_gnuplot_path != 0 && dump_prs_fft_gnuplot_path[0] != '\0') {
        prs_fft_gnuplot_fp = fopen(dump_prs_fft_gnuplot_path, "wb");
        if (prs_fft_gnuplot_fp == 0) {
            fprintf(stderr, "failed to open prs fft gnuplot dump: %s\n", dump_prs_fft_gnuplot_path);
            goto cleanup;
        }
    }

    fprintf(stderr, "open device\n");
    if (dab_sdr_device_open(&params, &device) != DAB_SDR_STATUS_OK || device == 0) {
        fprintf(stderr, "open failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
        (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "open device failed");
#endif
        goto cleanup;
    }
    fprintf(stderr, "configure device\n");
    if (strcmp(params.driver, "rtlsdr") == 0) {
        if (dab_rtlsdr_configure_device(device, &rtlsdr_config) != DAB_SDR_STATUS_OK) {
            fprintf(stderr, "device config failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
            (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "device configuration failed");
#endif
            goto cleanup;
        }
    } else if (dab_sdrplay_configure_device(device, &sdrplay_config) != DAB_SDR_STATUS_OK) {
        fprintf(stderr, "device config failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
        (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "device configuration failed");
#endif
        goto cleanup;
    }
    fprintf(stderr, "configure stream\n");
    if (device->vtbl->configure(device, &stream_config) != DAB_SDR_STATUS_OK) {
        fprintf(stderr, "stream config failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
        (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "stream configuration failed");
#endif
        goto cleanup;
    }
    fprintf(stderr, "open stream\n");
    if (device->vtbl->open_stream(device, &stream) != DAB_SDR_STATUS_OK || stream == 0) {
        fprintf(stderr, "open stream failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
        (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "open stream failed");
#endif
        goto cleanup;
    }
    fprintf(stderr, "start stream\n");
    if (stream->vtbl->start(stream) != DAB_SDR_STATUS_OK) {
        fprintf(stderr, "start failed\n");
#if defined(DAB_RECEIVE_NO_MAIN)
        (void)receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_ERROR, "start stream failed");
#endif
        goto cleanup;
    }

#if defined(DAB_RECEIVE_NO_MAIN)
    {
        uint64_t warmup_samples = (uint64_t)stream_config.sample_rate * 3u;
        uint64_t discarded_samples = 0u;

        if (receive_emit_status(receive_callback,
                                receive_user,
                                DAB_RECEIVE_EVENT_STATUS,
                                "Warming up receiver...") != 0) {
            rc = -2;
            goto cleanup;
        }
        while (discarded_samples < warmup_samples) {
            if (receive_config->cancel != 0 && receive_config->cancel(receive_config->cancel_user) != 0) {
                rc = -2;
                goto cleanup;
            }
            dab_sdr_status_t const read_status = dab_sdr_stream_read_timeout(
                stream,
                &src_block,
                stream_watchdog_timeout_ms);
            if (read_status == DAB_SDR_STATUS_TIMEOUT) {
                fprintf(stderr, "SDR input stalled during warmup\n");
                (void)receive_emit_status(receive_callback,
                                          receive_user,
                                          DAB_RECEIVE_EVENT_STREAM_STALLED,
                                          "SDR input stalled during receiver warmup");
                rc = DAB_RECEIVE_RESULT_STREAM_STALLED;
                goto cleanup;
            }
            if (read_status != DAB_SDR_STATUS_OK) {
                fprintf(stderr, "warmup read failed\n");
                (void)receive_emit_status(receive_callback,
                                          receive_user,
                                          DAB_RECEIVE_EVENT_ERROR,
                                          "warmup read failed");
                goto cleanup;
            }
            discarded_samples += src_block.sample_count;
        }
    }
#endif

    printf("sdrplay-audio start sample_rate=%u center_freq_hz=%llu agc=%s debug=%s simd=%s fft=%s ref_threshold=%.3f",
           stream_config.sample_rate,
           (unsigned long long)stream_config.center_freq_hz,
           sdrplay_config.gain_mode == DAB_SDRPLAY_GAIN_MODE_AUTO ? "on" : "off",
           g_debug_logs != 0 ? "on" : "off",
           simd_ops != 0 ? simd_ops->name : "unknown",
           fft.backend_name != 0 ? fft.backend_name : "unknown",
           ref_threshold);
    if (selected_audio_sid_valid != 0u) {
        printf(" sid=0x%08x", selected_audio_sid);
    }
    printf("\n");
    publish_playback_status(&sync);
#if defined(DAB_RECEIVE_NO_MAIN)
    {
        char status_message[128];
        if (selected_audio_sid_valid != 0u) {
            snprintf(status_message,
                     sizeof(status_message),
                     "Receiver started: %.3f MHz SID 0x%08x",
                     (double)stream_config.center_freq_hz / 1000000.0,
                     selected_audio_sid);
        } else {
            snprintf(status_message,
                     sizeof(status_message),
                     "Receiver started: %.3f MHz, automatic service selection",
                     (double)stream_config.center_freq_hz / 1000000.0);
        }
        if (receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_STATUS, status_message) != 0) {
            rc = -2;
            goto cleanup;
        }
    }
#endif

#if defined(DAB_RECEIVE_NO_MAIN)
    sync_diagnostics.acquisition_started_ns = dab_time_monotonic_ns();
#endif
    while (g_stop_requested == 0) {
        dab_sdr_block_view_t hist_view;
        const uint8_t locked_now = (uint8_t)(sync.state.locked != 0);

#if defined(DAB_RECEIVE_NO_MAIN)
        if (receive_config->cancel != 0 && receive_config->cancel(receive_config->cancel_user) != 0) {
            rc = -2;
            goto cleanup;
        }
#endif

        if (prev_locked != locked_now) {
            if (locked_now != 0u) {
#if defined(DAB_RECEIVE_NO_MAIN)
                if (lock_reported == 0u) {
                    char status_message[128];
                    snprintf(status_message,
                             sizeof(status_message),
                             "Signal locked: prs %.3f cfo %.1f Hz",
                             sync.state.prs_score,
                             sync.state.coarse_freq_error_hz);
                    if (receive_emit_status(receive_callback, receive_user, DAB_RECEIVE_EVENT_STATUS, status_message) != 0) {
                        rc = -2;
                        goto cleanup;
                    }
                    lock_reported = 1u;
                }
#endif
                if (reacquire_report_pending != 0u) {
                    printf("reacquired frame_start=%llu cfo=%.3f ifo=%d\n",
                           (unsigned long long)sync.state.frame_start_sample,
                           sync.state.coarse_freq_error_hz,
                           sync.state.carrier_offset_bins);
                    reacquire_report_pending = 0u;
                }
            } else {
                printf("lost-lock bad_frames=%u good_frames=%u prs_score=%.6f\n",
                       sync.state.bad_frames,
                       sync.state.good_frames,
                       sync.state.prs_score);
                reset_runtime_state(&detector,
                                    &sync,
                                    &ofdm,
                                    &tframe,
                                    &fic,
                                    &msc,
                                    &history,
                                    &pending,
                                    &last_predicted_fft_start,
                                    &audio,
                                    audio_debug_enabled,
                                    &announced_audio_sid);
                reacquire_report_pending = 1u;
                playing_reported = 0u;
                waiting_for_audio_reported = 0u;
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
                last_logo_generation = 0u;
#endif
#if defined(DAB_RECEIVE_NO_MAIN)
                lock_reported = 0u;
#endif
                samples_since_audio = 0u;
                last_audio_frame_start_sample = 0u;
                last_audio_blocks_read = 0u;
                last_audio_fic_frames_seen = 0u;
                last_audio_msc_frames_seen = 0u;
                last_audio_tframe_symbol_index = 0u;
            }
            prev_locked = (uint8_t)(sync.state.locked != 0);
        }

        {
            dab_sdr_status_t const read_status = dab_sdr_stream_read_timeout(
                stream,
                &src_block,
                stream_watchdog_timeout_ms);
            if (read_status == DAB_SDR_STATUS_TIMEOUT) {
                fprintf(stderr,
                        "SDR input stalled at block %llu\n",
                        (unsigned long long)blocks_read);
#if defined(DAB_RECEIVE_NO_MAIN)
                (void)receive_emit_status(receive_callback,
                                          receive_user,
                                          DAB_RECEIVE_EVENT_STREAM_STALLED,
                                          "SDR input stalled; measurements are stale");
                rc = DAB_RECEIVE_RESULT_STREAM_STALLED;
#endif
                goto cleanup;
            }
            if (read_status != DAB_SDR_STATUS_OK) {
                fprintf(stderr, "read failed at block %llu\n", (unsigned long long)blocks_read);
#if defined(DAB_RECEIVE_NO_MAIN)
                (void)receive_emit_status(receive_callback,
                                          receive_user,
                                          DAB_RECEIVE_EVENT_ERROR,
                                          "SDR input read failed");
#endif
                goto cleanup;
            }
        }
        blocks_read++;
        if (previous_input_block_timestamp_ns != 0u &&
            src_block.timestamp_ns >= previous_input_block_timestamp_ns) {
            input_block_interval_ns = src_block.timestamp_ns -
                                      previous_input_block_timestamp_ns;
        }
        previous_input_block_timestamp_ns = src_block.timestamp_ns;
        samples_since_audio += src_block.sample_count;
        if (ref_samples_fp != 0 &&
            append_ref_samples_file(ref_samples_fp,
                                    &ref_samples_scratch,
                                    &ref_samples_scratch_capacity,
                                    &src_block) != 0) {
            fprintf(stderr, "failed to write ref samples dump\n");
            goto cleanup;
        }
        history_append(&history, &src_block);

#if defined(DAB_RECEIVE_NO_MAIN)
        if (decoder_progress_seen != 0u) {
            if (UINT64_MAX - samples_since_decoder_progress < src_block.sample_count) {
                samples_since_decoder_progress = UINT64_MAX;
            } else {
                samples_since_decoder_progress += src_block.sample_count;
            }
            if (decoder_watchdog_samples != 0u &&
                sync.state.locked != 0 &&
                samples_since_decoder_progress >= decoder_watchdog_samples) {
                fprintf(stderr,
                        "DAB decoder stalled while IQ input remained active at block %llu\n",
                        (unsigned long long)blocks_read);
                (void)receive_emit_status(
                    receive_callback,
                    receive_user,
                    DAB_RECEIVE_EVENT_DECODER_STALLED,
                    "DAB decoding stalled while IQ input remains active; measurements are stale");
                rc = DAB_RECEIVE_RESULT_DECODER_STALLED;
                goto cleanup;
            }
        }
#endif

        if (dab_null_detect_process_i16(&detector, &src_block, &event) < 0) {
            fprintf(stderr, "null detector failed at block %llu\n", (unsigned long long)blocks_read);
            goto cleanup;
        }
        if (audio_recovery_enabled != 0 &&
            playing_reported != 0u && samples_since_audio >= audio_timeout_samples) {
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
            dab_msc_dabplus_debug_t audio_debug = {0};

            if (selected_audio_sid_valid != 0u &&
                dab_msc_get_primary_dabplus_debug(&msc, selected_audio_sid, &audio_debug) == 0) {
                printf("audio-timeout sid=0x%08x timeout_samples=%llu locked=%d prs_score=%.6f good_frames=%u bad_frames=%u timing_error=%d frame_start=%llu last_audio_frame_start=%llu frame_delta=%lld blocks=%llu last_audio_block=%llu block_delta=%lld fic_frames=%u last_audio_fic=%u fic_delta=%d msc_frames=%u last_audio_msc=%u msc_delta=%d tframe_symbol=%u last_audio_tframe_symbol=%u sync=%u superframe_valid=%u generation=%llu attempts=%u failures=%u rs_last=%u rs_total=%u last_ok=%u runtime_resets=%u reason=0x%02x\n",
                       selected_audio_sid,
                       (unsigned long long)samples_since_audio,
                       sync.state.locked,
                       sync.state.prs_score,
                       sync.state.good_frames,
                       sync.state.bad_frames,
                       sync.state.timing_error_samples,
                       (unsigned long long)sync.state.frame_start_sample,
                       (unsigned long long)last_audio_frame_start_sample,
                       (long long)(sync.state.frame_start_sample - last_audio_frame_start_sample),
                       (unsigned long long)blocks_read,
                       (unsigned long long)last_audio_blocks_read,
                       (long long)(blocks_read - last_audio_blocks_read),
                       fic.frames_seen,
                       last_audio_fic_frames_seen,
                       (int)(fic.frames_seen - last_audio_fic_frames_seen),
                       msc.frames_seen,
                       last_audio_msc_frames_seen,
                       (int)(msc.frames_seen - last_audio_msc_frames_seen),
                       tframe.symbol_index,
                       last_audio_tframe_symbol_index,
                       audio_debug.synchronized,
                       audio_debug.superframe_valid,
                       (unsigned long long)audio_debug.generation,
                       audio_debug.decode_attempts,
                       audio_debug.decode_failures,
                       audio_debug.rs_corrected_last_superframe,
                       audio_debug.rs_corrected_total,
                       audio_debug.last_decode_ok,
                       audio_debug.runtime_reset_count,
                       audio_debug.last_reconfig_reason);
            } else {
                printf("audio-timeout sid=0x%08x timeout_samples=%llu locked=%d prs_score=%.6f good_frames=%u bad_frames=%u timing_error=%d frame_start=%llu last_audio_frame_start=%llu frame_delta=%lld blocks=%llu last_audio_block=%llu block_delta=%lld fic_frames=%u last_audio_fic=%u fic_delta=%d msc_frames=%u last_audio_msc=%u msc_delta=%d tframe_symbol=%u last_audio_tframe_symbol=%u sync=0 superframe_valid=0 generation=0 attempts=0 failures=0 rs_last=0 rs_total=0 last_ok=0 runtime_resets=0 reason=0x00\n",
                       selected_audio_sid,
                       (unsigned long long)samples_since_audio,
                       sync.state.locked,
                       sync.state.prs_score,
                       sync.state.good_frames,
                       sync.state.bad_frames,
                       sync.state.timing_error_samples,
                       (unsigned long long)sync.state.frame_start_sample,
                       (unsigned long long)last_audio_frame_start_sample,
                       (long long)(sync.state.frame_start_sample - last_audio_frame_start_sample),
                       (unsigned long long)blocks_read,
                       (unsigned long long)last_audio_blocks_read,
                       (long long)(blocks_read - last_audio_blocks_read),
                       fic.frames_seen,
                       last_audio_fic_frames_seen,
                       (int)(fic.frames_seen - last_audio_fic_frames_seen),
                       msc.frames_seen,
                       last_audio_msc_frames_seen,
                       (int)(msc.frames_seen - last_audio_msc_frames_seen),
                       tframe.symbol_index,
                       last_audio_tframe_symbol_index);
            }
#else
            printf("audio-timeout sid=0x%08x timeout_samples=%llu locked=%d\n",
                   selected_audio_sid,
                   (unsigned long long)samples_since_audio,
                   sync.state.locked);
#endif
            reset_runtime_state(&detector,
                                &sync,
                                &ofdm,
                                &tframe,
                                &fic,
                                &msc,
                                &history,
                                &pending,
                                &last_predicted_fft_start,
                                &audio,
                                audio_debug_enabled,
                                &announced_audio_sid);
            reacquire_report_pending = 1u;
            playing_reported = 0u;
            waiting_for_audio_reported = 0u;
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
            last_logo_generation = 0u;
#endif
            samples_since_audio = 0u;
            last_audio_frame_start_sample = 0u;
            last_audio_blocks_read = 0u;
            last_audio_fic_frames_seen = 0u;
            last_audio_msc_frames_seen = 0u;
            last_audio_tframe_symbol_index = 0u;
            prev_locked = 0u;
            continue;
        }
        if (audio_recovery_enabled != 0 &&
            playing_reported == 0u &&
            selected_audio_sid_valid != 0u &&
            sync.state.locked != 0 &&
            samples_since_audio >= audio_timeout_samples) {
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
            dab_msc_dabplus_debug_t audio_debug = {0};

            if (dab_msc_get_primary_dabplus_debug(&msc, selected_audio_sid, &audio_debug) == 0) {
                printf("audio-recovery-reset sid=0x%08x timeout_samples=%llu sync=%u superframe_valid=%u attempts=%u failures=%u\n",
                       selected_audio_sid,
                       (unsigned long long)samples_since_audio,
                       audio_debug.synchronized,
                       audio_debug.superframe_valid,
                       audio_debug.decode_attempts,
                       audio_debug.decode_failures);
            } else {
                printf("audio-recovery-reset sid=0x%08x timeout_samples=%llu sync=0 superframe_valid=0 attempts=0 failures=0\n",
                       selected_audio_sid,
                       (unsigned long long)samples_since_audio);
            }
#else
            printf("audio-recovery-reset sid=0x%08x timeout_samples=%llu\n",
                   selected_audio_sid,
                   (unsigned long long)samples_since_audio);
#endif
            reset_runtime_state(&detector,
                                &sync,
                                &ofdm,
                                &tframe,
                                &fic,
                                &msc,
                                &history,
                                &pending,
                                &last_predicted_fft_start,
                                &audio,
                                audio_debug_enabled,
                                &announced_audio_sid);
            reacquire_report_pending = 1u;
            playing_reported = 0u;
            waiting_for_audio_reported = 0u;
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
            last_logo_generation = 0u;
#endif
            samples_since_audio = 0u;
            prev_locked = 0u;
            continue;
        }

        if (event.length != 0u && !sync.state.locked) {
            if (dab_prs_candidate_from_null(&acquire, &event, &pending.candidate) == 0) {
                pending.pending = 1;
                pending.predicted = 0;
                pending.event = event;
                DAB_DEBUG_LOG("null sample_index=%llu length=%u candidate_fft=%llu search_start=%llu search_end=%llu\n",
                              (unsigned long long)event.sample_index,
                              event.length,
                              (unsigned long long)pending.candidate.prs_fft_start_sample,
                              (unsigned long long)dab_prs_candidate_search_start_sample(&pending.candidate),
                              (unsigned long long)dab_prs_candidate_search_end_sample(&pending.candidate));
            }
        }

        if (!pending.pending && sync.state.locked) {
            dab_prs_candidate_t predicted_candidate = {0};

            init_predicted_candidate(&acquire, &sync, &predicted_candidate);
            if (predicted_candidate.prs_fft_start_sample != last_predicted_fft_start) {
                pending.pending = 1;
                pending.predicted = 1;
                pending.candidate = predicted_candidate;
                pending.event = (dab_null_event_t){0};
                last_predicted_fft_start = predicted_candidate.prs_fft_start_sample;
                DAB_DEBUG_LOG("predict candidate_fft=%llu search_start=%llu search_end=%llu\n",
                              (unsigned long long)pending.candidate.prs_fft_start_sample,
                              (unsigned long long)dab_prs_candidate_search_start_sample(&pending.candidate),
                              (unsigned long long)dab_prs_candidate_search_end_sample(&pending.candidate));
            }
        }

        if (!pending.pending) {
            continue;
        }

        {
            uint64_t required_end = dab_prs_candidate_search_end_sample(&pending.candidate) + acquire_config.fft_samples;
            if (sync.state.locked) {
                required_end += ((uint64_t)DAB_TFRAME_TOTAL_SYMBOLS * acquire_config.symbol_samples);
            }
            if (!history_contains_sample_range(&history,
                                               dab_prs_candidate_search_start_sample(&pending.candidate),
                                               required_end)) {
                continue;
            }
        }

        hist_view = history_view(&history);
        {
            dab_prs_result_t coarse = {0};
            dab_prs_reference_score_t ref_score = {0};
            dab_prs_snr_result_t prs_snr = {0};
            float prs_plot_i[DAB_MODE_I_ACTIVE_CARRIERS];
            float prs_plot_q[DAB_MODE_I_ACTIVE_CARRIERS];
            int coarse_rc = dab_prs_score_search_i16(&cp_score, &hist_view, &pending.candidate, &coarse);

            if (coarse_rc == 1) {
                float cfo_for_fft = coarse.coarse_freq_error_hz;
                if (sync.state.locked && sync.state.bad_frames == 0u) {
                    cfo_for_fft = sync.state.coarse_freq_error_hz;
                }
                if (dab_prs_score_symbol_i16_mode_i_diff_cfo(&fft,
                                                             &hist_view,
                                                             coarse.prs_fft_start_sample,
                                                             cfo_for_fft,
                                                             fft_i,
                                                             fft_q,
                                                             &ref_score) == 0) {
                    int sync_rc;
                    float applied_prs_timing = 0.0f;
                    uint64_t prs_fft_start_sample =
                        apply_prs_fine_timing(coarse.prs_fft_start_sample,
                                              -ref_score.fine_timing_error_samples,
                                              prs_fine_timing_limit,
                                              &applied_prs_timing);
                    if (prs_fft_start_sample != coarse.prs_fft_start_sample &&
                        dab_prs_score_symbol_i16_mode_i_diff_cfo(&fft,
                                                                 &hist_view,
                                                                 prs_fft_start_sample,
                                                                 cfo_for_fft,
                                                                 fft_i,
                                                                 fft_q,
                                                                 &ref_score) != 0) {
                        pending.pending = 0;
                        pending.predicted = 0;
                        continue;
                    }
                    if (ref_score.carrier_offset_bins != 0) {
                        (void)dab_prs_fft_apply_bin_shift(fft_i,
                                                          fft_q,
                                                          acquire_config.fft_samples,
                                                          -ref_score.carrier_offset_bins);
                    }
                    if (!prs_fft_dump_written &&
                        dump_prs_fft_path != 0 &&
                        dump_prs_fft_path[0] != '\0') {
                        memcpy(prs_fft_dump.bins[0], fft_i, sizeof(prs_fft_dump.bins[0]));
                        memcpy(prs_fft_dump.bins[1], fft_q, sizeof(prs_fft_dump.bins[1]));
                        if (write_binary_file(dump_prs_fft_path,
                                              &prs_fft_dump,
                                              sizeof(prs_fft_dump)) == 0) {
                            prs_fft_dump_written = 1;
                            fprintf(stderr, "prs_fft_dump=%s\n", dump_prs_fft_path);
                        }
                    }
                    if (dab_ofdm_extract_active_carriers_mode_i(fft_i, fft_q, active_i, active_q) != 0) {
                        pending.pending = 0;
                        pending.predicted = 0;
                        continue;
                    }
                    if (receiver_metrics_enabled) {
                        if (dab_prs_measure_rf_input_i16(&hist_view,
                                                        prs_fft_start_sample,
                                                        acquire_config.fft_samples,
                                                        &rf_input_metrics) == 0) {
                            sync.state.rf_level_dbfs = rf_input_metrics.rms_dbfs;
                            sync.state.rf_level_valid = 1;
                        } else {
                            memset(&rf_input_metrics, 0, sizeof(rf_input_metrics));
                            sync.state.rf_level_dbfs = 0.0f;
                            sync.state.rf_level_valid = 0;
                        }
                        if (dab_prs_estimate_spectrum_cn_mode_i_f32(fft_i,
                                                                   fft_q,
                                                                   &sync.state.spectrum_cn_db) == 0) {
                            sync.state.spectrum_cn_valid = 1;
                        } else {
                            sync.state.spectrum_cn_db = 0.0f;
                            sync.state.spectrum_cn_valid = 0;
                        }
                        if (dab_prs_estimate_equalized_snr_f32(active_i,
                                                               active_q,
                                                               ofdm.prs_ref_i,
                                                               ofdm.prs_ref_q,
                                                               DAB_MODE_I_ACTIVE_CARRIERS,
                                                               &prs_snr) == 0) {
                            sync.state.receiver_snr_db = prs_snr.snr_db;
                            sync.state.receiver_snr_valid = 1;
                        } else if (dab_prs_score_to_snr_db(ref_score.score, &sync.state.receiver_snr_db) == 0) {
                            sync.state.receiver_snr_valid = 1;
                        } else {
                            sync.state.receiver_snr_db = 0.0f;
                            sync.state.receiver_snr_valid = 0;
                        }
                    } else {
                        sync.state.receiver_snr_db = 0.0f;
                        sync.state.receiver_snr_valid = 0;
                        sync.state.spectrum_cn_db = 0.0f;
                        sync.state.spectrum_cn_valid = 0;
                        sync.state.rf_level_dbfs = 0.0f;
                        sync.state.rf_level_valid = 0;
                    }
                    phase_correct_prs_for_plot(&ofdm, active_i, active_q, prs_plot_i, prs_plot_q);
                    if (prs_fft_gnuplot_fp != 0 &&
                        append_fft_gnuplot_frame(prs_fft_gnuplot_fp,
                                                 prs_fft_gnuplot_frame++,
                                                 "prs",
                                                 prs_fft_start_sample,
                                                 prs_plot_i,
                                                 prs_plot_q,
                                                 DAB_MODE_I_ACTIVE_CARRIERS) != 0) {
                        fprintf(stderr, "failed to append prs fft gnuplot dump\n");
                        goto cleanup;
                    }
                    DAB_DEBUG_LOG("prs fft_start=%llu cp_score=%.6f ref_score=%.6f ifo=%d cfo_meas=%.3f fine_timing=%.3f applied=%.0f mode=%d locked=%d\n",
                                  (unsigned long long)prs_fft_start_sample,
                                  coarse.prs_score,
                                  ref_score.score,
                                  ref_score.carrier_offset_bins,
                                  coarse.coarse_freq_error_hz,
                                  ref_score.fine_timing_error_samples,
                                  applied_prs_timing,
                                  sync.state.mode,
                                  sync.state.locked);

                    {
#if defined(DAB_RECEIVE_NO_MAIN)
                        const int locked_before_update = sync.state.locked;
#endif

                        sync.state.cp_correlation_peak = coarse.prs_score;
                        sync.state.cp_correlation_valid = 1;
                        sync.state.fft_timing_offset_samples = ref_score.fine_timing_error_samples;
                        sync.state.fft_timing_valid = 1;
                        if (sync.state.locked) {
                            sync_rc = dab_sync_on_prs_track(&sync,
                                                            prs_fft_start_sample,
                                                            ref_score.score,
                                                            coarse.coarse_freq_error_hz,
                                                            ref_score.carrier_offset_bins);
                        } else {
                            dab_sync_on_null_candidate(&sync, &pending.event);
                            sync_rc = dab_sync_on_prs_acquire(&sync,
                                                              prs_fft_start_sample,
                                                              ref_score.score,
                                                              coarse.coarse_freq_error_hz,
                                                              ref_score.carrier_offset_bins);
                        }

#if defined(DAB_RECEIVE_NO_MAIN)
                        {
                            const uint64_t sync_now_ns = dab_time_monotonic_ns();
                            if (locked_before_update == 0 && sync.state.locked != 0) {
                                if (sync_diagnostics.acquisition_started_ns != 0u &&
                                    sync_now_ns >= sync_diagnostics.acquisition_started_ns) {
                                    sync_diagnostics.last_acquisition_duration_ns =
                                        sync_now_ns - sync_diagnostics.acquisition_started_ns;
                                }
                                if (sync_diagnostics.ever_locked != 0) {
                                    sync_diagnostics.reacquisition_count++;
                                }
                                sync_diagnostics.ever_locked = 1;
                                sync_diagnostics.lock_started_ns = sync_now_ns;
                            } else if (locked_before_update != 0 && sync.state.locked == 0) {
                                sync_diagnostics.loss_count++;
                                sync_diagnostics.acquisition_started_ns = sync_now_ns;
                                sync_diagnostics.lock_started_ns = 0u;
                            }
                        }
#endif
                    }

                    if (!sync.state.locked) {
                        last_predicted_fft_start = 0u;
                        dab_ofdm_reset(&ofdm);
                        dab_tframe_reset(&tframe);
                        if (pending.predicted) {
                            DAB_DEBUG_LOG("track-loss source=predict bad=%u mode=%d locked=%d\n",
                                          sync.state.bad_frames,
                                          sync.state.mode,
                                          sync.state.locked);
                        }
                    }

                    if (ref_score.score >= ref_threshold) {
                        DAB_DEBUG_LOG("sync-update rc=%d source=%s frame_start=%llu prs_score=%.6f bad=%u good=%u mode=%d locked=%d timing_error=%d cfo_out=%.3f cfo_pi=%.3f cfo_err=%.3f ifo=%d\n",
                                      sync_rc,
                                      pending.predicted ? "predict" : "null",
                                      (unsigned long long)sync.state.frame_start_sample,
                                      sync.state.prs_score,
                                      sync.state.bad_frames,
                                      sync.state.good_frames,
                                      sync.state.mode,
                                      sync.state.locked,
                                      sync.state.timing_error_samples,
                                      sync.state.coarse_freq_error_hz,
                                      sync.state.cfo_integrator_hz,
                                      sync.state.fine_freq_error_hz,
                                      sync.state.carrier_offset_bins);
                    }
                    publish_playback_status(&sync);
#if defined(DAB_RECEIVE_NO_MAIN)
                    snapshot_pending = 1u;
                    if (sync.state.locked != 0) {
                        decoder_progress_seen = 1u;
                        samples_since_decoder_progress = 0u;
                    }
#endif

                    {
                        dab_ofdm_buffers_t ofdm_buffers;
                        dab_ofdm_result_t ofdm_result;
                        uint64_t data_fft_start;
                        dab_tframe_result_t tframe_result;
                        char data_kind[32];
                        char diff_kind[32];
                        unsigned int symbol_idx;

                        ofdm_buffers.active_i = active_i;
                        ofdm_buffers.active_q = active_q;
                        ofdm_buffers.diff_i = diff_i;
                        ofdm_buffers.diff_q = diff_q;
                        ofdm_buffers.deintl_i = deintl_i;
                        ofdm_buffers.deintl_q = deintl_q;
                        ofdm_buffers.soft_a = soft_a;
                        ofdm_buffers.soft_b = soft_b;

                        dab_ofdm_reset(&ofdm);
                        dab_tframe_reset(&tframe);
                        (void)dab_ofdm_process_mode_i(&ofdm,
                                                      fft_i,
                                                      fft_q,
                                                      prs_fft_start_sample,
                                                      DAB_OFDM_SYMBOL_PRS,
                                                      &ofdm_buffers,
                                                      &ofdm_result);
#if defined(DAB_RECEIVE_NO_MAIN)
                        if (measurement_state != 0) {
                            if (dab_receive_measurement_begin(
                                measurement_state,
                                receive_config->measurement_decimation,
                                &fft,
                                fft_i,
                                fft_q,
                                &ofdm) == 0 && measurement_state->collecting) {
                                (void)dab_receive_measurement_capture_null(
                                    measurement_state,
                                    &hist_view,
                                    prs_fft_start_sample,
                                    stream_config.sample_rate,
                                    acquire_config.null_samples,
                                    acquire_config.guard_samples,
                                    sync.config.expected_frame_samples);
                            }
                        }
#endif
                        (void)dab_ofdm_extract_active_carriers_mode_i(fft_i,
                                                                      fft_q,
                                                                      raw_active_i,
                                                                      raw_active_q);
                        memcpy(fic_active_dump.carriers[0][0],
                               active_i,
                               sizeof(active_i[0]) * 1537u);
                        memcpy(fic_active_dump.carriers[0][1],
                               active_q,
                               sizeof(active_q[0]) * 1537u);
                        memcpy(fic_raw_active_dump.carriers[0][0],
                               raw_active_i,
                               sizeof(raw_active_i[0]) * 1537u);
                        memcpy(fic_raw_active_dump.carriers[0][1],
                               raw_active_q,
                               sizeof(raw_active_q[0]) * 1537u);

                        for (symbol_idx = 0u; symbol_idx < DAB_TFRAME_TOTAL_SYMBOLS; ++symbol_idx) {
                            data_fft_start = prs_fft_start_sample +
                                             ((uint64_t)(symbol_idx + 1u) * acquire_config.symbol_samples);
                            if (!history_contains_sample_range(&history,
                                                               data_fft_start,
                                                               data_fft_start + acquire_config.fft_samples)) {
                                break;
                            }
                            if (dab_prs_fft_execute_i16_cfo(&fft,
                                                            &hist_view,
                                                            data_fft_start,
                                                            cfo_for_fft,
                                                            fft_i,
                                                            fft_q) != 0) {
                                break;
                            }
                            if (ref_score.carrier_offset_bins != 0) {
                                (void)dab_prs_fft_apply_bin_shift(fft_i,
                                                                  fft_q,
                                                                  acquire_config.fft_samples,
                                                                  -ref_score.carrier_offset_bins);
                            }
                            if (symbol_idx == 0u &&
                                dab_ofdm_extract_active_carriers_mode_i(fft_i,
                                                                        fft_q,
                                                                        raw_active_i,
                                                                        raw_active_q) != 0) {
                                break;
                            }
                            if (dab_ofdm_process_mode_i(&ofdm,
                                                        fft_i,
                                                        fft_q,
                                                        data_fft_start,
                                                        DAB_OFDM_SYMBOL_DATA,
                                                        &ofdm_buffers,
                                                        &ofdm_result) != 0) {
                                break;
                            }
                            if (prs_fft_gnuplot_fp != 0) {
                                snprintf(data_kind, sizeof(data_kind), "data%u", symbol_idx);
                            }
                            if (prs_fft_gnuplot_fp != 0 &&
                                append_fft_gnuplot_frame(prs_fft_gnuplot_fp,
                                                         prs_fft_gnuplot_frame++,
                                                         data_kind,
                                                         data_fft_start,
                                                         active_i,
                                                         active_q,
                                                         DAB_MODE_I_ACTIVE_CARRIERS) != 0) {
                                fprintf(stderr, "failed to append data fft gnuplot dump\n");
                                goto cleanup;
                            }
                            if (prs_fft_gnuplot_fp != 0 && ofdm_result.have_diff) {
                                snprintf(diff_kind, sizeof(diff_kind), "diff%u", symbol_idx);
                                if (append_fft_gnuplot_frame(prs_fft_gnuplot_fp,
                                                             prs_fft_gnuplot_frame++,
                                                             diff_kind,
                                                             data_fft_start,
                                                             diff_i,
                                                             diff_q,
                                                             DAB_MODE_I_DATA_CARRIERS) != 0) {
                                    fprintf(stderr, "failed to append diff fft gnuplot dump\n");
                                    goto cleanup;
                                }
                            }
                            (void)dab_ofdm_extract_active_carriers_mode_i(fft_i,
                                                                          fft_q,
                                                                          raw_active_i,
                                                                          raw_active_q);
                            if (ofdm_result.have_diff) {
                                const float cpe_deg =
                                    ofdm_result.have_softbits
                                        ? decision_directed_phase_error_deg(deintl_i,
                                                                            deintl_q,
                                                                            DAB_MODE_I_DATA_CARRIERS)
                                        : 0.0f;
#if defined(DAB_RECEIVE_NO_MAIN)
                                if (measurement_state != 0 && ofdm_result.have_softbits) {
                                    dab_receive_measurement_add_symbol(measurement_state,
                                                                       diff_i,
                                                                       diff_q,
                                                                       deintl_i,
                                                                       deintl_q,
                                                                       cpe_deg);
                                }
#endif
                                if (ofdm_result.have_softbits && apply_data_cpe_correction) {
                                    rotate_complex_f32(deintl_i,
                                                       deintl_q,
                                                       DAB_MODE_I_DATA_CARRIERS,
                                                       -cpe_deg);
                                    if (dab_ofdm_qpsk_soft_decode_mode_i(deintl_i,
                                                                         deintl_q,
                                                                         soft_a,
                                                                         soft_b) != 0) {
                                        break;
                                    }
                                }
                                const float diff_power = (diff_i[0] * diff_i[0]) + (diff_q[0] * diff_q[0]);
                                DAB_DEBUG_LOG("ofdm data_fft_start=%llu diff0_re=%.6f diff0_im=%.6f diff0_power=%.6f data_cpe_deg=%.3f data_cpe_corr=%d",
                                              (unsigned long long)data_fft_start,
                                              diff_i[0],
                                              diff_q[0],
                                              diff_power,
                                              cpe_deg,
                                              apply_data_cpe_correction);
                                if (ofdm_result.have_softbits) {
                                        DAB_DEBUG_LOG(" soft0=(%d,%d) soft1=(%d,%d)",
                                                      (int)soft_a[0],
                                                      (int)soft_b[0],
                                                      (int)soft_a[1],
                                                      (int)soft_b[1]);
                                    if (dab_tframe_push_symbol(&tframe,
                                                               data_fft_start,
                                                               soft_a,
                                                               soft_b,
                                                               &tframe_result) == 0) {
                                        if (tframe_result.symbol_index < DAB_TFRAME_FIC_SYMBOLS) {
                                            memcpy(fic_active_dump.carriers[tframe_result.symbol_index + 1u][0],
                                                   active_i,
                                                   sizeof(active_i[0]) * 1537u);
                                            memcpy(fic_active_dump.carriers[tframe_result.symbol_index + 1u][1],
                                                   active_q,
                                                   sizeof(active_q[0]) * 1537u);
                                            memcpy(fic_raw_active_dump.carriers[tframe_result.symbol_index + 1u][0],
                                                   raw_active_i,
                                                   sizeof(raw_active_i[0]) * 1537u);
                                            memcpy(fic_raw_active_dump.carriers[tframe_result.symbol_index + 1u][1],
                                                   raw_active_q,
                                                   sizeof(raw_active_q[0]) * 1537u);
                                            memcpy(fic_diff_dump.carriers[tframe_result.symbol_index][0],
                                                   diff_i,
                                                   sizeof(diff_i[0]) * 1537u);
                                            memcpy(fic_diff_dump.carriers[tframe_result.symbol_index][1],
                                                   diff_q,
                                                   sizeof(diff_q[0]) * 1537u);
                                            memcpy(fic_carrier_dump.carriers[tframe_result.symbol_index][0],
                                                   deintl_i,
                                                   sizeof(deintl_i[0]) * 1536u);
                                            memcpy(fic_carrier_dump.carriers[tframe_result.symbol_index][1],
                                                   deintl_q,
                                                   sizeof(deintl_q[0]) * 1536u);
                                            memcpy(fic_symbol_dump.softbits[tframe_result.symbol_index][0],
                                                   soft_a,
                                                   sizeof(soft_a[0]) * 1536u);
                                            memcpy(fic_symbol_dump.softbits[tframe_result.symbol_index][1],
                                                   soft_b,
                                                   sizeof(soft_b[0]) * 1536u);
                                        }
                                        DAB_DEBUG_LOG(" tframe_symbol=%u frame_complete=%d",
                                                      tframe_result.symbol_index,
                                                      tframe_result.frame_complete);
                                        if (tframe_result.frame_complete) {
#if defined(DAB_RECEIVE_NO_MAIN)
                                            if (measurement_state != 0) {
                                                measurement_pending = 1u;
                                                measurement_frame_start_sample =
                                                    tframe_result.frame_start_sample;
                                            }
#endif
                                            {
                                                const int fic_result = dab_fic_process_frame(
                                                    &fic,
                                                    tframe_result.frame_start_sample,
                                                    fic_softbits,
                                                    DAB_TFRAME_FIC_SOFTBITS);
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
                                                if (fic_result == 0) {
                                                    dab_gui_embedded_audio_ensemble_metadata_update(
                                                        &fic.repo.current);
                                                }
#endif
                                                const int msc_result = fic_result == 0
                                                    ? dab_msc_process_frame_with_fic(
                                                          &msc,
                                                          tframe_result.frame_start_sample,
                                                          msc_softbits,
                                                          DAB_TFRAME_MSC_SOFTBITS,
                                                          &fic.repo.current)
                                                    : -1;
#if defined(DAB_RECEIVE_NO_MAIN)
                                                if (fic_result == 0 &&
                                                    receive_emit_catalog(receive_config,
                                                                        catalog_current,
                                                                        catalog_candidate,
                                                                        &catalog_sequence,
                                                                        fic.frames_seen,
                                                                        src_block.timestamp_ns,
                                                                         stream_config.center_freq_hz,
                                                                         &fic.repo.current) != 0) {
                                                    rc = -2;
                                                    goto cleanup;
                                                }
#endif
                                                if (fic_result == 0 && msc_result == 0) {
                                                const dab_msc_decoded_component_t *audio_component = 0;
                                                const dab_fic_label_t *label = 0;
#if defined(DAB_HAVE_AUDIO_PLAYBACK) || defined(DAB_RECEIVE_NO_MAIN)
                                                dab_msc_dabplus_superframe_t superframe = {0};
                                                dab_msc_dabplus_debug_t audio_debug = {0};
#endif

                                                DAB_DEBUG_LOG(" fic_frames=%u fic_blocks=%u fic_valid_fibs=%u",
                                                              fic.frames_seen,
                                                              fic.fic_blocks_decoded_last_frame,
                                                              fic.valid_fibs_last_frame);
                                                {
                                                    uint32_t fic_block_index;
                                                    for (fic_block_index = 0u;
                                                         fic_block_index < DAB_FIC_BLOCKS_PER_FRAME;
                                                         ++fic_block_index) {
                                                        const dab_fic_debug_block_t *info =
                                                            &fic.block_info_last_frame[fic_block_index];
                                                        DAB_DEBUG_LOG(" fic_block%u=(valid=%u pol=%u pack=%u scr=%u byte=%u)",
                                                                      fic_block_index,
                                                                      info->valid_fibs,
                                                                      info->polarity_variant,
                                                                      info->pack_variant,
                                                                      info->scramble_variant,
                                                                      info->byte_variant);
                                                    }
                                                }
                                                DAB_DEBUG_LOG(" msc_frames=%u msc_edge=(%d,%d)",
                                                              msc.frames_seen,
                                                              (int)msc.first_softbit,
                                                              (int)msc.last_softbit);
                                                if (fic.valid_fibs_last_frame > 0u) {
                                                    DAB_DEBUG_LOG("\n");
                                                    if (g_debug_logs != 0) {
                                                        print_fic_repo_summary(&fic.repo);
                                                    }
                                                }
                                                audio_component =
                                                    selected_audio_sid_valid != 0u
                                                        ? find_selected_audio_component(&msc, selected_audio_sid)
                                                        : 0;
#if defined(DAB_RECEIVE_NO_MAIN)
                                                if (audio_component == 0 &&
                                                    selected_audio_sid_valid != 0u &&
                                                    selected_sid_fallback_reported == 0u &&
                                                    fic.frames_seen > 30u) {
                                                    const dab_msc_decoded_component_t *fallback_component =
                                                        find_first_audio_component(&msc);
                                                    if (fallback_component != 0) {
                                                        char status_message[160];
                                                        snprintf(status_message,
                                                                 sizeof(status_message),
                                                                 "Selected SID 0x%08x not found; playing SID 0x%08x",
                                                                 selected_audio_sid,
                                                                 fallback_component->sid);
                                                        if (receive_emit_status(receive_callback,
                                                                                receive_user,
                                                                                DAB_RECEIVE_EVENT_STATUS,
                                                                                status_message) != 0) {
                                                            rc = -2;
                                                            goto cleanup;
                                                        }
                                                        selected_audio_sid = fallback_component->sid;
                                                        selected_audio_sid_valid = 1u;
                                                        selected_sid_fallback_reported = 1u;
                                                        samples_since_audio = 0u;
                                                        audio_component = fallback_component;
                                                    }
                                                }
#endif
                                                if (audio_component == 0 && selected_audio_sid_valid == 0u) {
                                                    audio_component = find_first_audio_component(&msc);
                                                    if (audio_component != 0) {
                                                        selected_audio_sid = audio_component->sid;
                                                        selected_audio_sid_valid = 1u;
                                                        dab_msc_set_service_filter(&msc, selected_audio_sid);
                                                        samples_since_audio = 0u;
                                                    }
                                                }
                                                if (audio_component != 0 &&
                                                    (!selected_audio_sid_valid || selected_audio_sid != audio_component->sid)) {
                                                    selected_audio_sid = audio_component->sid;
                                                    selected_audio_sid_valid = 1u;
                                                    dab_msc_set_service_filter(&msc, selected_audio_sid);
                                                    samples_since_audio = 0u;
                                                }
                                                if (selected_audio_sid_valid != 0) {
                                                    label = fic_repo_find_label(&fic.repo.current,
                                                                                DAB_FIC_LABEL_SCOPE_SERVICE,
                                                                                1u,
                                                                                selected_audio_sid,
                                                                                0u,
                                                                                0u);
                                                }
                                                if (selected_audio_sid_valid != 0 &&
                                                    announced_audio_sid != selected_audio_sid) {
                                                    announced_audio_sid = selected_audio_sid;
                                                    printf("\nservice-discovered sid=0x%08x", selected_audio_sid);
                                                    if (label != 0 && label->text[0] != '\0') {
                                                        printf(" label=\"%s\"", label->text);
                                                    }
                                                    printf("\n");
                                                    waiting_for_audio_reported = 0u;
                                                }
#if defined(DAB_HAVE_AUDIO_PLAYBACK) || defined(DAB_RECEIVE_NO_MAIN)
                                                if (selected_audio_sid_valid != 0 &&
                                                    dab_msc_get_primary_dabplus_superframe(&msc,
                                                                                           selected_audio_sid,
                                                                                           &superframe) == 0 &&
                                                    superframe.generation !=
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
                                                        audio.last_generation
#else
                                                        last_receive_generation
#endif
                                                    ) {
#if defined(DAB_GUI_PLAYBACK_EMBEDDED)
                                                    if (superframe.generation != last_logo_generation) {
                                                        dab_gui_embedded_audio_process_superframe(&superframe);
                                                        last_logo_generation = superframe.generation;
                                                    }
#endif
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
                                                    if (dab_audio_playback_consume_superframe(&audio, &superframe) != 0) {
                                                        goto cleanup;
                                                    }
#else
                                                    if (receive_emit_superframe(receive_callback,
                                                                                receive_user,
                                                                                selected_audio_sid,
                                                                                stream_config.center_freq_hz,
                                                                                &superframe,
                                                                                &audio_format_state) != 0) {
                                                        rc = -2;
                                                        goto cleanup;
                                                    }
                                                    last_receive_generation = superframe.generation;
#endif
                                                    samples_since_audio = 0u;
                                                    last_audio_frame_start_sample = sync.state.frame_start_sample;
                                                    last_audio_blocks_read = blocks_read;
                                                    last_audio_fic_frames_seen = fic.frames_seen;
                                                    last_audio_msc_frames_seen = msc.frames_seen;
                                                    last_audio_tframe_symbol_index = tframe.symbol_index;
                                                    if (playing_reported == 0u) {
                                                        const dab_fic_label_t *playing_label =
                                                            fic_repo_find_label(&fic.repo.current,
                                                                                DAB_FIC_LABEL_SCOPE_SERVICE,
                                                                                1u,
                                                                                selected_audio_sid,
                                                                                0u,
                                                                                0u);

                                                        printf("playing sid=0x%08x", selected_audio_sid);
                                                        if (playing_label != 0 && playing_label->text[0] != '\0') {
                                                            printf(" label=\"%s\"", playing_label->text);
                                                        }
                                                        printf("\n");
                                                        playing_reported = 1u;
                                                        waiting_for_audio_reported = 0u;
                                                    }
                                                } else if (selected_audio_sid_valid != 0 &&
                                                           playing_reported == 0u &&
                                                           dab_msc_get_primary_dabplus_debug(&msc,
                                                                                            selected_audio_sid,
                                                                                            &audio_debug) == 0 &&
                                                           waiting_for_audio_reported == 0u) {
                                                        printf("waiting-for-audio sid=0x%08x", selected_audio_sid);
                                                        if (label != 0 && label->text[0] != '\0') {
                                                            printf(" label=\"%s\"", label->text);
                                                        }
                                                        printf(" sync=%u superframe_valid=%u generation=%llu attempts=%u failures=%u rs_last=%u rs_total=%u last_ok=%u runtime_resets=%u reason=0x%02x\n",
                                                               audio_debug.synchronized,
                                                               audio_debug.superframe_valid,
                                                               (unsigned long long)audio_debug.generation,
                                                               audio_debug.decode_attempts,
                                                               audio_debug.decode_failures,
                                                               audio_debug.rs_corrected_last_superframe,
                                                               audio_debug.rs_corrected_total,
                                                               audio_debug.last_decode_ok,
                                                               audio_debug.runtime_reset_count,
                                                               audio_debug.last_reconfig_reason);
                                                        waiting_for_audio_reported = 1u;
                                                }
#endif
                                                if (!fic_dump_written &&
                                                    dump_fic_path != 0 &&
                                                    dump_fic_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_path,
                                                                      fic_softbits,
                                                                      sizeof(*fic_softbits) * DAB_TFRAME_FIC_SOFTBITS) == 0) {
                                                    fic_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_dump=%s", dump_fic_path);
                                                }
                                                if (!fic_symbols_dump_written &&
                                                    dump_fic_symbols_path != 0 &&
                                                    dump_fic_symbols_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_symbols_path,
                                                                      &fic_symbol_dump,
                                                                      sizeof(fic_symbol_dump)) == 0) {
                                                    fic_symbols_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_symbols_dump=%s", dump_fic_symbols_path);
                                                }
                                                if (!fic_carriers_dump_written &&
                                                    dump_fic_carriers_path != 0 &&
                                                    dump_fic_carriers_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_carriers_path,
                                                                      &fic_carrier_dump,
                                                                      sizeof(fic_carrier_dump)) == 0) {
                                                    fic_carriers_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_carriers_dump=%s", dump_fic_carriers_path);
                                                }
                                                if (!fic_diff_dump_written &&
                                                    dump_fic_diff_path != 0 &&
                                                    dump_fic_diff_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_diff_path,
                                                                      &fic_diff_dump,
                                                                      sizeof(fic_diff_dump)) == 0) {
                                                    fic_diff_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_diff_dump=%s", dump_fic_diff_path);
                                                }
                                                if (!fic_active_dump_written &&
                                                    dump_fic_active_path != 0 &&
                                                    dump_fic_active_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_active_path,
                                                                      &fic_active_dump,
                                                                      sizeof(fic_active_dump)) == 0) {
                                                    fic_active_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_active_dump=%s", dump_fic_active_path);
                                                }
                                                if (!fic_raw_active_dump_written &&
                                                    dump_fic_raw_active_path != 0 &&
                                                    dump_fic_raw_active_path[0] != '\0' &&
                                                    write_binary_file(dump_fic_raw_active_path,
                                                                      &fic_raw_active_dump,
                                                                      sizeof(fic_raw_active_dump)) == 0) {
                                                    fic_raw_active_dump_written = 1;
                                                    DAB_DEBUG_LOG(" fic_raw_active_dump=%s", dump_fic_raw_active_path);
                                                }
                                                }
                                            }
                                        }
                                    }
                                }
                                DAB_DEBUG_LOG("\n");
                            }
                        }
                    }
                }
            }
        }

#if defined(DAB_RECEIVE_NO_MAIN)
        if (measurement_pending != 0u) {
            dab_receive_measurement_frame_t measurement_frame;
            if (dab_receive_measurement_finish(measurement_state,
                                               measurement_sequence + 1u,
                                               src_block.timestamp_ns,
                                               stream_config.center_freq_hz,
                                               measurement_frame_start_sample,
                                               stream_config.sample_rate,
                                               &measurement_frame) == 0) {
                measurement_sequence++;
                if (receive_config->measurement(&measurement_frame,
                                                receive_config->measurement_user) != 0) {
                    rc = -2;
                    goto cleanup;
                }
            }
            measurement_pending = 0u;
        }
        if (snapshot_pending != 0u) {
            const uint64_t now_ns = dab_time_monotonic_ns();
            const uint64_t late_threshold_ns = stream_config.sample_rate != 0u
                ? (2000000000ull * (uint64_t)src_block.sample_count) /
                  (uint64_t)stream_config.sample_rate
                : 0u;
            processing_latency_ns = src_block.timestamp_ns != 0u &&
                                    now_ns >= src_block.timestamp_ns
                ? now_ns - src_block.timestamp_ns
                : 0u;
            if (late_threshold_ns != 0u && processing_latency_ns > late_threshold_ns) {
                processing_late_count++;
            }
            if (receive_emit_snapshot(receive_config,
                                      &snapshot_sequence,
                                      &src_block,
                                      &stream_config,
                                      blocks_read,
                                      params.driver,
                                      stream,
                                      &sync,
                                      &fic,
                                      &msc,
                                      &rf_input_metrics,
                                      &sdrplay_config,
                                      input_block_interval_ns,
                                      processing_latency_ns,
                                      processing_late_count,
                                      &sync_diagnostics,
                                      selected_audio_sid_valid,
                                      selected_audio_sid) != 0) {
                rc = -2;
                goto cleanup;
            }
            snapshot_pending = 0u;
        }
#endif
        pending.pending = 0;
        pending.predicted = 0;
    }

    dropped_blocks = strcmp(params.driver, "rtlsdr") == 0 ?
        dab_rtlsdr_stream_dropped_blocks(stream) : dab_sdrplay_stream_dropped_blocks(stream);
    printf("summary blocks=%llu dropped_blocks=%u mode=%d locked=%d frame_start=%llu prs_score=%.6f cfo=%.3f ifo=%d\n",
           (unsigned long long)blocks_read,
           dropped_blocks,
           sync.state.mode,
           sync.state.locked,
           (unsigned long long)sync.state.frame_start_sample,
           sync.state.prs_score,
           sync.state.coarse_freq_error_hz,
           sync.state.carrier_offset_bins);
    rc = 0;

cleanup:
#if defined(DAB_HAVE_AUDIO_PLAYBACK)
    dab_audio_playback_close(&audio);
#endif
    if (prs_fft_gnuplot_fp != 0) {
        fclose(prs_fft_gnuplot_fp);
    }
    if (ref_samples_fp != 0) {
        fclose(ref_samples_fp);
    }
    free(ref_samples_scratch);
#if defined(DAB_RECEIVE_NO_MAIN)
    free(catalog_candidate);
    free(catalog_current);
    free(measurement_state);
#endif
    if (stream != 0) {
        (void)stream->vtbl->stop(stream);
        dab_sdr_stream_close(stream);
    }
    if (device != 0) {
        dab_sdr_device_close(device);
    }
    history_destroy(&history);
    dab_fic_destroy(&fic);
    free(frame_softbits);
    free(msc_softbits);
    free(fic_softbits);
    free(soft_b);
    free(soft_a);
    free(deintl_q);
    free(deintl_i);
    free(diff_q);
    free(diff_i);
    free(prev_active_q);
    free(prev_active_i);
    free(raw_active_q);
    free(raw_active_i);
    free(active_q);
    free(active_i);
    free(fft_q);
    free(fft_i);
    return rc;
}
