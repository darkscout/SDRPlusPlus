#pragma once

enum {
    WATERFALL_IFACE_CMD_GET_NOISE_FLOOR_ENABLED,
    WATERFALL_IFACE_CMD_SET_NOISE_FLOOR_ENABLED,
    WATERFALL_IFACE_CMD_ACQUIRE_NOISE_FLOOR,
    WATERFALL_IFACE_CMD_RELEASE_NOISE_FLOOR,
    WATERFALL_IFACE_CMD_GET_NOISE_FLOOR_AT_FREQ,
};

struct WaterfallNoiseFloorInfo {
    int width;
    double lowFreq;
    double highFreq;
    float* data;
};
