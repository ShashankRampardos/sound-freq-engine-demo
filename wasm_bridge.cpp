// wasm_bridge.cpp
#include "sound_freq_engine.h"
#include <chrono>

static SfeEngine* gEngine = nullptr;
static double gLastComputeUs = 0.0;

extern "C" {

void wasm_init(int sampleRate, int frameSize, int hopSize,
               double minFreq, double maxFreq,
               double yinThreshold, int smoothingWindow) {
    SfeConfig cfg = sfe_default_config();
    cfg.sampleRate      = sampleRate;
    cfg.frameSize       = frameSize;
    cfg.hopSize         = hopSize;
    cfg.minFreq         = minFreq;
    cfg.maxFreq         = maxFreq;
    cfg.yinThreshold    = yinThreshold;
    cfg.smoothingWindow = smoothingWindow;

    if (!gEngine) {
        gEngine = sfe_create(cfg);
    } else {
        sfe_update_config(gEngine, cfg);
    }
}

void wasm_push_audio(const float* samples, int count) {
    if (!gEngine) return;
    auto t0 = std::chrono::high_resolution_clock::now();
    sfe_push_float(gEngine, samples, count);
    auto t1 = std::chrono::high_resolution_clock::now();
    gLastComputeUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
}

void wasm_reset() {
    if (gEngine) sfe_reset(gEngine);
}

double wasm_get_freq()        { return gEngine ? sfe_get_latest(gEngine).frequency : 0.0; }
double wasm_get_clarity()     { return gEngine ? sfe_get_latest(gEngine).clarity   : 0.0; }
double wasm_get_rms()         { return gEngine ? sfe_get_latest(gEngine).rms       : 0.0; }
double wasm_get_frame_index() { return gEngine ? static_cast<double>(sfe_get_latest(gEngine).frameIndex) : 0.0; }
double wasm_get_compute_us()  { return gLastComputeUs; }

} // extern "C"