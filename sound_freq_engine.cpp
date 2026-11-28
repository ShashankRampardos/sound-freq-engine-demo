// sound_freq_engine.cpp
#include "sound_freq_engine.h"
#include <vector>
#include <cmath>
#include <algorithm>
#include <mutex>
#include <cstring>

namespace {
constexpr int kMaxSmoothingWindow = 31;
constexpr int kMinFrameSize = 64;
} // namespace

struct SfeEngine {
    SfeConfig config{};

    // Pre-allocated streaming & DSP buffers (zero audio-thread allocations)
    std::vector<float>  ringBuffer;
    std::vector<float>  linearFrame;
    std::vector<double> yinBuffer;

    int writeIdx = 0;
    int samplesFilled = 0;
    int samplesSinceLastHop = 0;

    // Fixed-size circular median buffer on object memory
    double smoothHist[kMaxSmoothingWindow]{};
    int    smoothCount = 0;
    int    smoothWriteIdx = 0;

    // Thread synchronization
    std::mutex processMtx;
    std::mutex outputMtx;

    SfeResult         latestResult{};
    uint64_t          frameCounter = 0;
    SfeOutputCallback callback = nullptr;
    void*             userData = nullptr;

    void configureBuffers(SfeConfig cfg) {
        if (cfg.sampleRate <= 0) cfg.sampleRate = 44100;
        if (cfg.frameSize < kMinFrameSize) cfg.frameSize = kMinFrameSize;
        if (cfg.hopSize <= 0) cfg.hopSize = cfg.frameSize / 4;
        if (cfg.hopSize > cfg.frameSize) cfg.hopSize = cfg.frameSize;
        if (cfg.minFreq <= 1.0) cfg.minFreq = 50.0;
        if (cfg.maxFreq <= cfg.minFreq) cfg.maxFreq = cfg.minFreq + 100.0;
        if (cfg.yinThreshold <= 0.0 || cfg.yinThreshold >= 1.0) cfg.yinThreshold = 0.15;
        cfg.smoothingWindow = std::clamp(cfg.smoothingWindow, 1, kMaxSmoothingWindow);

        config = cfg;
        ringBuffer.assign(config.frameSize, 0.0f);
        linearFrame.assign(config.frameSize, 0.0f);
        yinBuffer.assign((config.frameSize / 2) + 4, 0.0);

        resetStateUnlocked();
    }

    void resetStateUnlocked() {
        std::fill(ringBuffer.begin(), ringBuffer.end(), 0.0f);
        writeIdx = 0;
        samplesFilled = 0;
        samplesSinceLastHop = 0;
        smoothCount = 0;
        smoothWriteIdx = 0;

        std::lock_guard<std::mutex> outLock(outputMtx);
        latestResult = SfeResult{0.0, 0.0, 0.0, frameCounter};
    }

    double applyMedianSmoothing(double rawFreq) {
        int win = config.smoothingWindow;
        if (win <= 1) return rawFreq;

        smoothHist[smoothWriteIdx] = rawFreq;
        smoothWriteIdx = (smoothWriteIdx + 1) % win;
        if (smoothCount < win) {
            ++smoothCount;
        }

        double scratch[kMaxSmoothingWindow];
        for (int i = 0; i < smoothCount; ++i) {
            scratch[i] = smoothHist[i];
        }
        int mid = smoothCount / 2;
        std::nth_element(scratch, scratch + mid, scratch + smoothCount);
        return scratch[mid];
    }

    SfeResult analyzeLinearFrame(const float* samples, int length) {
        SfeResult res{};

        // 1. RMS Loudness
        double sumSq = 0.0;
        for (int i = 0; i < length; ++i) {
            double s = static_cast<double>(samples[i]);
            sumSq += s * s;
        }
        res.rms = std::sqrt(sumSq / length);

        // Digital silence fast-path (avoids wasting CPU when mic is muted)
        if (res.rms < 1e-6) {
            smoothCount = 0;
            smoothWriteIdx = 0;
            return res;
        }

        // 2. YIN Lag Bounds
        int halfLen = length / 2;
        int minTau = std::max(2, static_cast<int>(config.sampleRate / config.maxFreq));
        int maxTau = std::min(halfLen - 2, static_cast<int>(config.sampleRate / config.minFreq));
        if (minTau >= maxTau) {
            return res;
        }

        // 3. Difference Function + Cumulative Mean Normalized Difference (CMNDF)
        yinBuffer[0] = 1.0;
        double runningSum = 0.0;

        for (int tau = 1; tau <= maxTau + 1; ++tau) {
            double diff = 0.0;
            const float* x1 = samples;
            const float* x2 = samples + tau;
            for (int j = 0; j < halfLen; ++j) {
                double delta = static_cast<double>(x1[j]) - static_cast<double>(x2[j]);
                diff += delta * delta;
            }
            runningSum += diff;
            yinBuffer[tau] = (runningSum > 1e-12) ? (diff * tau / runningSum) : 1.0;
        }

        // 4. First-Dip Thresholding (locks onto fundamental, avoids octave errors)
        int bestTau = -1;
        for (int tau = minTau; tau <= maxTau; ++tau) {
            if (yinBuffer[tau] < config.yinThreshold) {
                while (tau + 1 <= maxTau && yinBuffer[tau + 1] < yinBuffer[tau]) {
                    ++tau;
                }
                bestTau = tau;
                break;
            }
        }

        // Fallback to global minimum if no dip crossed yinThreshold
        if (bestTau == -1) {
            auto minIt = std::min_element(yinBuffer.begin() + minTau,
                                          yinBuffer.begin() + maxTau + 1);
            bestTau = static_cast<int>(std::distance(yinBuffer.begin(), minIt));
        }

        res.clarity = std::clamp(1.0 - yinBuffer[bestTau], 0.0, 1.0);

        // 5. Parabolic Interpolation for sub-sample frequency precision
        double betterTau = static_cast<double>(bestTau);
        if (bestTau > 0 && bestTau < maxTau) {
            double s0 = yinBuffer[bestTau - 1];
            double s1 = yinBuffer[bestTau];
            double s2 = yinBuffer[bestTau + 1];
            double denom = s0 - 2.0 * s1 + s2;
            if (std::abs(denom) > 1e-12) {
                double shift = std::clamp(0.5 * (s0 - s2) / denom, -1.0, 1.0);
                betterTau += shift;
            }
        }

        double rawFreq = static_cast<double>(config.sampleRate) / betterTau;
        res.frequency = applyMedianSmoothing(rawFreq);
        return res;
    }

    void publishOutput(SfeResult res) {
        SfeOutputCallback cbCopy = nullptr;
        void* userDataCopy = nullptr;

        {
            std::lock_guard<std::mutex> outLock(outputMtx);
            ++frameCounter;
            res.frameIndex = frameCounter;
            latestResult = res;
            cbCopy = callback;
            userDataCopy = userData;
        }

        // Invoke callback outside lock to prevent deadlocks
        if (cbCopy) {
            cbCopy(res, userDataCopy);
        }
    }

    void pushSample(float sample) {
        ringBuffer[writeIdx] = sample;
        writeIdx = (writeIdx + 1) % config.frameSize;

        if (samplesFilled < config.frameSize) {
            ++samplesFilled;
        }
        ++samplesSinceLastHop;

        if (samplesFilled == config.frameSize && samplesSinceLastHop >= config.hopSize) {
            samplesSinceLastHop = 0;

            // Unwrap circular buffer chronologically into linearFrame
            int idx = writeIdx;
            for (int k = 0; k < config.frameSize; ++k) {
                linearFrame[k] = ringBuffer[idx];
                idx = (idx + 1) % config.frameSize;
            }

            SfeResult out = analyzeLinearFrame(linearFrame.data(), config.frameSize);
            publishOutput(out);
        }
    }
};

extern "C" {

SfeConfig sfe_default_config(void) {
    SfeConfig cfg{};
    cfg.sampleRate      = 44100;
    cfg.frameSize       = 2048;
    cfg.hopSize         = 512;
    cfg.minFreq         = 50.0;
    cfg.maxFreq         = 4000.0;
    cfg.yinThreshold    = 0.15;
    cfg.smoothingWindow = 1;
    return cfg;
}

SfeEngine* sfe_create(SfeConfig config) {
    auto* engine = new SfeEngine();
    engine->configureBuffers(config);
    return engine;
}

void sfe_destroy(SfeEngine* engine) {
    delete engine;
}

void sfe_reset(SfeEngine* engine) {
    if (!engine) return;
    std::lock_guard<std::mutex> lock(engine->processMtx);
    engine->resetStateUnlocked();
}

void sfe_update_config(SfeEngine* engine, SfeConfig config) {
    if (!engine) return;
    std::lock_guard<std::mutex> lock(engine->processMtx);
    engine->configureBuffers(config);
}

void sfe_set_callback(SfeEngine* engine, SfeOutputCallback callback, void* userData) {
    if (!engine) return;
    std::lock_guard<std::mutex> outLock(engine->outputMtx);
    engine->callback = callback;
    engine->userData = userData;
}

SfeResult sfe_get_latest(SfeEngine* engine) {
    if (!engine) return SfeResult{0.0, 0.0, 0.0, 0};
    std::lock_guard<std::mutex> outLock(engine->outputMtx);
    return engine->latestResult;
}

void sfe_push_float(SfeEngine* engine, const float* samples, int count) {
    if (!engine || !samples || count <= 0) return;
    std::lock_guard<std::mutex> lock(engine->processMtx);
    for (int i = 0; i < count; ++i) {
        engine->pushSample(samples[i]);
    }
}

void sfe_push_int16(SfeEngine* engine, const int16_t* samples, int count) {
    if (!engine || !samples || count <= 0) return;
    std::lock_guard<std::mutex> lock(engine->processMtx);
    constexpr float kScale = 1.0f / 32768.0f;
    for (int i = 0; i < count; ++i) {
        engine->pushSample(static_cast<float>(samples[i]) * kScale);
    }
}

SfeResult sfe_process_frame(SfeEngine* engine, const float* samples, int count) {
    if (!engine || !samples || count < kMinFrameSize) {
        return SfeResult{0.0, 0.0, 0.0, 0};
    }
    std::lock_guard<std::mutex> lock(engine->processMtx);
    int effectiveLen = std::min(count, engine->config.frameSize);
    SfeResult res = engine->analyzeLinearFrame(samples, effectiveLen);
    engine->publishOutput(res);
    return engine->latestResult;
}

} // extern "C"