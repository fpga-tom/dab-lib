#include "sdrplay_adapter.h"
#include "sdrplay_api.h"

#include "test_support.h"

void test_sdrplay_api_reports_unusable_when_not_loaded(void) {
    dab_sdrplay_api_t api = {0};

    TEST_ASSERT(dab_sdrplay_api_is_usable(&api) == 0);
}

static dab_sdrplay_rx_channel_params_t mock_channels[2];
static dab_sdrplay_dev_params_t mock_dev_params;
static dab_sdrplay_device_params_t mock_params;
static dab_sdrplay_tuner_select_t mock_expected_tuner;
static unsigned int mock_block_count;

static int mock_ok(void) { return 0; }

static int mock_version(float *version) {
    *version = 3.15f;
    return 0;
}

static int mock_get_devices(dab_sdrplay_api_device_t *devices, unsigned int *count,
                            unsigned int capacity) {
    TEST_ASSERT(capacity > 0u);
    devices[0] = (dab_sdrplay_api_device_t){0};
    devices[0].hwVer = DAB_SDRPLAY_HW_RSPDUO;
    devices[0].tuner = DAB_SDRPLAY_TUNER_BOTH;
    devices[0].rspDuoMode = DAB_SDRPLAY_RSPDUO_MODE_SINGLE_TUNER |
                             DAB_SDRPLAY_RSPDUO_MODE_DUAL_TUNER;
    *count = 1u;
    return 0;
}

static int mock_select(dab_sdrplay_api_device_t *device) {
    TEST_ASSERT(device->tuner == (uint32_t)mock_expected_tuner);
    TEST_ASSERT(device->rspDuoMode == DAB_SDRPLAY_RSPDUO_MODE_SINGLE_TUNER);
    return 0;
}

static int mock_release(dab_sdrplay_api_device_t *device) { (void)device; return 0; }
static int mock_uninit(void *dev) { (void)dev; return 0; }

static int mock_get_params(void *dev, dab_sdrplay_device_params_t **params) {
    (void)dev;
    *params = &mock_params;
    return 0;
}

static int mock_update(void *dev, dab_sdrplay_tuner_select_t tuner,
                       dab_sdrplay_reason_for_update_t reason,
                       dab_sdrplay_reason_for_update_ext1_t reason_ext1) {
    (void)dev;
    (void)reason;
    (void)reason_ext1;
    TEST_ASSERT(tuner == mock_expected_tuner);
    return 0;
}

static int mock_init(void *dev, dab_sdrplay_api_callbacks_t *callbacks, void *context) {
    short i = 12, q = -3;
    int b = mock_expected_tuner == DAB_SDRPLAY_TUNER_B;
    dab_sdrplay_stream_callback_fn stream_cb = b ? callbacks->stream_b_cb : callbacks->stream_a_cb;
    (void)dev;
    TEST_ASSERT(mock_channels[b].tunerParams.rfFreq.rfHz == 213360000.0);
    TEST_ASSERT(mock_channels[!b].tunerParams.rfFreq.rfHz == 0.0);
    TEST_ASSERT(b || mock_channels[0].rspDuoTunerParams.tuner1AmPortSel ==
                     DAB_SDRPLAY_RSPDUO_AMPORT_50_OHM);
    TEST_ASSERT(stream_cb != 0);
    stream_cb(&i, &q, 0, 1u, 0u, context);
    return 0;
}

static void mock_samples(const int16_t *i, const int16_t *q, uint32_t count,
                         uint64_t index, uint64_t time_ns, void *user) {
    (void)index;
    (void)time_ns;
    (void)user;
    TEST_ASSERT(count == 1u && i[0] == 12 && q[0] == -3);
    mock_block_count++;
}

void test_sdrplay_rspduo_selects_and_streams_requested_tuner(void) {
    dab_sdrplay_api_t api = {0};
    dab_stream_config_t stream = {0};
    dab_sdrplay_config_t config;
    int antenna;

    api.loaded = 1;
    api.open_api = mock_ok;
    api.close_api = mock_ok;
    api.api_version = mock_version;
    api.get_devices = mock_get_devices;
    api.select_device = mock_select;
    api.release_device = mock_release;
    api.get_device_params = mock_get_params;
    api.init = mock_init;
    api.uninit = mock_uninit;
    api.update = mock_update;

    stream.sample_rate = 2048000u;
    stream.center_freq_hz = 213360000u;
    stream.bandwidth_hz = 1536000u;
    stream.gain_db = 40;
    dab_sdrplay_default_config(&config);

    for (antenna = DAB_SDRPLAY_ANTENNA_AUTO; antenna <= DAB_SDRPLAY_ANTENNA_B; ++antenna) {
        dab_sdrplay_adapter_t *adapter;
        mock_channels[0] = (dab_sdrplay_rx_channel_params_t){0};
        mock_channels[1] = (dab_sdrplay_rx_channel_params_t){0};
        mock_channels[0].rspDuoTunerParams.tuner1AmPortSel = 1u;
        mock_block_count = 0u;
        config.antenna = (dab_sdrplay_antenna_t)antenna;
        mock_expected_tuner = antenna == DAB_SDRPLAY_ANTENNA_B ? DAB_SDRPLAY_TUNER_B : DAB_SDRPLAY_TUNER_A;
        mock_params.devParams = &mock_dev_params;
        mock_params.rxChannelA = mock_expected_tuner == DAB_SDRPLAY_TUNER_A ? &mock_channels[0] : 0;
        mock_params.rxChannelB = mock_expected_tuner == DAB_SDRPLAY_TUNER_B ? &mock_channels[1] : 0;

        adapter = dab_sdrplay_real_adapter_create(&stream, &config, &api);
        TEST_ASSERT(adapter != 0);
        TEST_ASSERT(adapter->vtbl->start(adapter, mock_samples, 0) == DAB_SDR_STATUS_OK);
        TEST_ASSERT(mock_block_count == 1u);
        TEST_ASSERT(adapter->vtbl->stop(adapter) == DAB_SDR_STATUS_OK);
        adapter->vtbl->destroy(adapter);
    }
}
