#include <gui/waterfall_interface.h>
#include <gui/gui.h>
#include <core.h>

static void waterfallInterfaceHandler(int code, void* in, void* out, void* ctx) {
    switch (code) {
    case WATERFALL_IFACE_CMD_GET_NOISE_FLOOR_ENABLED:
        if (out) { *(bool*)out = gui::waterfall.getNoiseFloorEnabled(); }
        break;
    case WATERFALL_IFACE_CMD_SET_NOISE_FLOOR_ENABLED:
        if (in) { gui::waterfall.setNoiseFloorEnabled(*(bool*)in); }
        break;
    case WATERFALL_IFACE_CMD_ACQUIRE_NOISE_FLOOR:
        if (out) {
            WaterfallNoiseFloorInfo* info = (WaterfallNoiseFloorInfo*)out;
            info->data = gui::waterfall.acquireNoiseFloor(info->width);
            info->lowFreq = gui::waterfall.getViewOffset() + gui::waterfall.getCenterFrequency() - (gui::waterfall.getViewBandwidth() / 2.0);
            info->highFreq = gui::waterfall.getViewOffset() + gui::waterfall.getCenterFrequency() + (gui::waterfall.getViewBandwidth() / 2.0);
        }
        break;
    case WATERFALL_IFACE_CMD_RELEASE_NOISE_FLOOR:
        gui::waterfall.releaseNoiseFloor();
        break;
    case WATERFALL_IFACE_CMD_GET_NOISE_FLOOR_AT_FREQ:
        if (in && out) {
            *(float*)out = gui::waterfall.getNoiseFloorAtFreq(*(double*)in);
        }
        break;
    }
}

void waterfallComInit() {
    core::modComManager.registerInterface("waterfall", "waterfall", waterfallInterfaceHandler, NULL);
}

void waterfallComEnd() {
    core::modComManager.unregisterInterface("waterfall");
}
