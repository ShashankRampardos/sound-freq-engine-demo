// sound_freq_engine.h
#ifndef SOUND_FREQ_ENGINE_H
#define SOUND_FREQ_ENGINE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SfeEngine SfeEngine;

typedef struct {
    int    sampleRate;       // e.g., 44100 or 48000 Hz
    int    frameSize;        // Analysis window size (e.g., 2048 for >= 43 Hz, 1024 for >= 86 Hz)
    int    hopSize;          // Stream step size (e.g., 512 -> ~11.6 ms latency hop at 44.1 kHz)
    double minFreq;          // Lowest frequency to search in Hz (e.g., 50.0)
    double maxFreq;          // Highest frequency to search in Hz (e.g., 4000.0)
    double yinThreshold;     // First-dip threshold (default: 0.15; lower = stricter harmonic lock)
    int    smoothingWindow;  // Median filter frames (1 = raw/zero-lag, 3-5 = jitter-free; max 31)
} SfeConfig;

typedef struct {
    double   frequency;      // Fundamental frequency in Hz (0.0 on dead silence)
    double   clarity;        // Pitch periodicity confidence: 0.0 (noise) to 1.0 (pure tone)
    double   rms;            // Root-mean-square loudness: 0.0 (silence) to 1.0 (full scale)
    uint64_t frameIndex;     // Monotonic counter incremented on every processed hop
} SfeResult;

// Live output stream callback signature
typedef void (*SfeOutputCallback)(SfeResult result, void* userData);

// General-purpose defaults (44.1 kHz, 2048 frame, 512 hop, 50-4000 Hz, threshold 0.15)
SfeConfig sfe_default_config(void);

// Lifecycle (allocates all memory upfront; zero heap allocations during audio streaming)
SfeEngine* sfe_create(SfeConfig config);
void       sfe_destroy(SfeEngine* engine);
void       sfe_reset(SfeEngine* engine);
void       sfe_update_config(SfeEngine* engine, SfeConfig config);

// Live Output Stream (Push via callback OR Pull via lock-safe polling)
void      sfe_set_callback(SfeEngine* engine, SfeOutputCallback callback, void* userData);
SfeResult sfe_get_latest(SfeEngine* engine);

// Live Input Stream (Feed variable-sized mic chunks directly from OS audio thread)
void sfe_push_float(SfeEngine* engine, const float* samples, int count);
void sfe_push_int16(SfeEngine* engine, const int16_t* samples, int count);

// Direct Synchronous Single-Frame Analysis (bypasses internal ring buffer)
SfeResult sfe_process_frame(SfeEngine* engine, const float* samples, int count);

#ifdef __cplusplus
}
#endif

#endif // SOUND_FREQ_ENGINE_H