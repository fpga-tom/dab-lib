/* Exercise the same private scan loop used by the GUI with deterministic IQ
   and a virtual clock. No device, wall-clock sleeps or recorded data needed. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "dab/core/fic.h"
static int scan_test_fic(dab_fic_state_t *, uint64_t, const int8_t *, uint32_t);

#define DAB_SCAN_NO_MAIN
#define dab_time_monotonic_ns scan_test_time_ns
#define dab_sdrplay_configure_device scan_test_configure
#define dab_fic_process_frame scan_test_fic
#include "../tools/dab_sdrplay_scan.c"
#undef dab_fic_process_frame
#undef dab_sdrplay_configure_device
#undef dab_time_monotonic_ns

#include "dab/core/prs_template.h"
#include "test_support.h"

enum { BLOCK = DAB_IQ_BLOCK_SAMPLES, FRAME = 196608, RATE = 2048000 };
enum scenario { DIP_GAP, INVALID_FIC, MISSED_PRS, TRACK_GAP, RESET, STALLED, CANCEL, LABELS };
static enum scenario scenario;
static scan_runtime_t runtime;
static int16_t frame_iq[2 * FRAME];
static int16_t noise[2 * BLOCK];
static int16_t dip[2 * BLOCK];
static uint64_t now_ns;
static unsigned reads;
static unsigned closes;

uint64_t scan_test_time_ns(void) {
    return now_ns;
}

static void build_iq(void) {
    float re[2048], im[2048];
    uint8_t active[2048];
    dab_prs_template_t templ;
    uint32_t seed = 1201u;
    int16_t *prs = frame_iq + 2 * (8000 + 2656);

    TEST_ASSERT(FRAME % BLOCK == 0);
    for (unsigned j = 0; j < 2 * FRAME; ++j) {
        seed = 1664525u * seed + 1013904223u;
        frame_iq[j] = (int16_t)((int)(seed >> 20) - 2048);
    }
    memcpy(noise, frame_iq, sizeof(noise));
    memcpy(dip, noise, sizeof(dip));
    memset(dip + 2 * 12000, 0, 2 * 2656 * sizeof(int16_t));

    /* Mode I NULL, PRS and cyclic prefix followed by undecodable data. */
    memset(frame_iq + 2 * 8000, 0, 2 * 2656 * sizeof(int16_t));
    TEST_ASSERT(dab_prs_template_init(&templ, 2048, re, im, active) == 0);
    TEST_ASSERT(dab_prs_template_load_mode_i(&templ) == 0);
    TEST_ASSERT(dab_prs_fft_execute_complex_f32(&runtime.fft, re, im, 1) == 0);
    for (unsigned n = 0; n < 2048; ++n) {
        prs[2 * (504 + n)] = (int16_t)lroundf(42 * 2048 * re[n]);
        prs[2 * (504 + n) + 1] = (int16_t)lroundf(42 * 2048 * im[n]);
    }
    memcpy(prs, prs + 2 * 2048, 2 * 504 * sizeof(int16_t));
}

static int scan_test_fic(dab_fic_state_t *state, uint64_t start, const int8_t *bits, uint32_t count) {
    if (scenario != LABELS) {
        return dab_fic_process_frame(state, start, bits, count);
    }
    /* A second service arrives late. It must not restart the label timer. */
    state->valid_fibs_last_frame = 1u;
    state->repo.current.service_count = reads < 100u ? 1u : 2u;
    return 0;
}

static dab_sdr_status_t read_iq(dab_sdr_stream_t *stream, dab_sdr_block_view_t *block,
                                uint32_t timeout_ms) {
    unsigned b = reads++;
    int16_t *iq;
    (void)stream;
    TEST_ASSERT(timeout_ms > 0u && timeout_ms <= 250u);
    TEST_ASSERT(reads <= 1300u);
    if (scenario == STALLED || scenario == CANCEL) {
        now_ns += (uint64_t)timeout_ms * 1000000ull;
        return DAB_SDR_STATUS_TIMEOUT;
    }
    if ((scenario == DIP_GAP && b >= 1u) || (scenario == TRACK_GAP && b >= 16u)) {
        ++b;
    }
    if (scenario == RESET && b >= 16u) {
        b -= 16u;
    }
    iq = frame_iq + 2 * (b * BLOCK % FRAME);
    if (scenario == DIP_GAP) {
        iq = b == 0u ? dip : noise;
    } else if (scenario == MISSED_PRS && b * BLOCK / FRAME == 1u) {
        iq = noise;
    }
    *block = (dab_sdr_block_view_t){iq, BLOCK, (uint64_t)b * BLOCK, 0};
    return DAB_SDR_STATUS_OK;
}

dab_sdr_status_t scan_test_configure(dab_sdr_device_t *device, const dab_sdrplay_config_t *config) {
    (void)device;
    (void)config;
    return DAB_SDR_STATUS_OK;
}

static dab_sdr_status_t configure(dab_sdr_device_t *device, const dab_stream_config_t *config) {
    (void)device;
    TEST_ASSERT(config->sample_rate == RATE);
    return DAB_SDR_STATUS_OK;
}

static dab_sdr_status_t start_stream(dab_sdr_stream_t *stream) {
    (void)stream;
    return DAB_SDR_STATUS_OK;
}

static void destroy_stream(dab_sdr_stream_t *stream) {
    (void)stream;
    ++closes;
}

static dab_sdr_status_t open_stream(dab_sdr_device_t *device, dab_sdr_stream_t **out) {
    static const dab_sdr_stream_vtbl_t ops = {
        .start = start_stream, .read_timeout = read_iq, .destroy = destroy_stream
    };
    static dab_sdr_stream_t stream = {&ops};
    (void)device;
    *out = &stream;
    return DAB_SDR_STATUS_OK;
}

static int cancelled(void *user) {
    (void)user;
    return scenario == CANCEL && reads > 0u;
}

static int run_scan(enum scenario input) {
    const dab_sdr_device_vtbl_t ops = {.configure = configure, .open_stream = open_stream};
    dab_sdr_device_t device = {.vtbl = &ops};
    dab_sdrplay_config_t cfg = {0};
    dab_scan_config_t config = {.cancel = cancelled};
    dab_scan_context_t context = {.config = &config};
    int result;

    scenario = input;
    reads = closes = 0u;
    now_ns = 0u;
    result = scan_frequency(&runtime, &device, "sdrplay", &cfg, NULL,
                            kBandIIIChannels, 0, 4, 40, NULL, &context);
    TEST_ASSERT(closes == 1u);
    return result;
}

int main(void) {
    TEST_ASSERT(scan_runtime_init(&runtime, RATE) == 0);
    build_iq();
    TEST_ASSERT(run_scan(DIP_GAP) == 0);
    TEST_ASSERT(reads == 4 * RATE / BLOCK && !runtime.pending.pending);
    TEST_ASSERT(run_scan(INVALID_FIC) == 0);
    TEST_ASSERT(reads == 4 * RATE / BLOCK && runtime.fic.frames_seen >= 40u);
    TEST_ASSERT(runtime.fic.total_valid_fibs == 0u);
    TEST_ASSERT(run_scan(MISSED_PRS) == 0);
    TEST_ASSERT(reads == 4 * RATE / BLOCK && runtime.fic.frames_seen >= 38u);
    TEST_ASSERT(run_scan(TRACK_GAP) == 0);
    TEST_ASSERT(reads == 4 * RATE / BLOCK && runtime.fic.frames_seen >= 38u);
    TEST_ASSERT(run_scan(RESET) == 0);
    TEST_ASSERT(reads == 4 * RATE / BLOCK && runtime.fic.frames_seen >= 38u);
    TEST_ASSERT(run_scan(STALLED) == 0);
    TEST_ASSERT(now_ns == 4000000000ull);
    TEST_ASSERT(run_scan(CANCEL) == -2 && reads == 1u);
    TEST_ASSERT(run_scan(LABELS) == 2);
    TEST_ASSERT(reads == 2u + 10 * RATE / BLOCK);
    scan_runtime_destroy(&runtime);
    puts("scan tests passed");
    return 0;
}
