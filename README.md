# C++ Sound-to-Frequency Engine (WebAssembly)

A real-time, low-latency monophonic pitch and frequency detection engine written in **C++17** and compiled to **WebAssembly (WASM)** via Emscripten. Designed for zero heap allocations on the audio thread, it runs directly inside modern desktop and mobile browsers at sub-millisecond speeds ($\approx 200\text{--}400\ \mu\text{s}$ per audio hop) with no backend server required.

The repository includes an interactive, mobile-responsive web application featuring two specialized modes:
1. **Flute & Vocal Tuner Mode:** Displays real-time frequency ($\text{Hz}$), Western musical notes ($C, C\#, D\dots$), movable Indian Sargam ($Sa, re, Re, ga, Ga\dots$), and a $\pm 15\text{ cents}$ visual tuning meter.
2. **Snore Detection Mode:** Uses low-frequency tracking ($25\text{--}300\text{ Hz}$) combined with an adaptive background noise floor to detect and count snoring bursts while ignoring steady fan or room noise.

---

## Table of Contents

1. [System Architecture](#system-architecture)
2. [DSP & Audio Jargon Glossary](#dsp--audio-jargon-glossary)
3. [How the YIN Algorithm Works](#how-the-yin-algorithm-works)
4. [Music Theory & Flute Acoustics Guide](#music-theory--flute-acoustics-guide)
5. [Snore Detection Logic](#snore-detection-logic)
6. [Hardware & Algorithm Limitations](#hardware--algorithm-limitations)
7. [Recommended Parameter Presets](#recommended-parameter-presets)
8. [C++ WebAssembly Bridge API](#c-webassembly-bridge-api)
9. [Building & Running Locally](#building--running-locally)

---

## System Architecture

To prevent UI animations from blocking audio capture—and to avoid garbage-collection pauses—audio samples flow through a dedicated pipeline:

```text
+-----------------------+
|   Device Microphone   |  (Raw PCM, echoCancellation & noiseSuppression OFF)
+-----------+-----------+
            |
            v  128-sample blocks (AudioWorklet Thread)
+-----------------------+
|   Web Audio Worklet   |  Captures Float32Array frames without blocking UI
+-----------+-----------+
            |
            v  Shared Linear Memory (Module.HEAPF32)
+-----------------------+
|  C++17 YIN DSP Core   |  Ring Buffer -> Difference Fn -> CMNDF -> Median Filter
|  (sfe_wasm.wasm)      |  Executes in ~200 - 400 microseconds per hop
+-----------+-----------+
            |
            v  Polled via requestAnimationFrame (60 FPS UI Thread)
+-----------------------+
|  Tuner / Snore UI     |  Hz, Western/Sargam Note, Cents Needle & Live Graph
+-----------------------+
```

* **Zero-Churn Memory Buffer:** A single `Float32Array` region ($4096 \times 4\text{ bytes}$) is pre-allocated once via `Module._malloc()` when WASM initializes. Every microphone callback writes directly into `Module.HEAPF32`, eliminating runtime memory allocation overhead.

---

## DSP & Audio Jargon Glossary

If you are revisiting this project later or exploring Digital Signal Processing (DSP) for the first time, here is what every term in the engine and UI means:

### 1. WASM (WebAssembly)
WebAssembly is a binary instruction format that allows C++ code to run inside web browsers at near-native speed. Compiling the C++ engine with `em++` produces two files:
* `sfe_wasm.wasm`: The compiled binary C++ DSP engine.
* `sfe_wasm.js`: Lightweight JavaScript glue code that loads the binary and exposes C functions (such as `Module._wasm_push_audio`) to the browser.

### 2. AudioWorklet
A modern Web Audio API interface that processes raw microphone audio on a high-priority, separate audio thread. Unlike older `ScriptProcessorNode` APIs, an `AudioWorklet` does not stutter when the user scrolls, resizes the browser, or renders canvas graphs.

### 3. Sample Rate ($f_s$)
The number of audio snapshots captured per second by your microphone hardware—typically **$44,100\text{ Hz}$** or **$48,000\text{ Hz}$**. At $48,000\text{ Hz}$, one sample represents $\frac{1}{48000}\text{ seconds} \approx 20.83\ \mu\text{s}$ of audio.

### 4. Frame Size ($N$) — *Analysis Window*
The total number of consecutive audio samples analyzed together to compute one pitch estimate (e.g., `1024`, `2048`, or `4096` samples).
* **Why it matters:** Time-domain pitch detectors like YIN require at least **2 full wave cycles** inside the analysis window to detect a frequency reliably:
  $$f_{\min} \approx \frac{2 \cdot f_s}{N}$$
* At $f_s = 48,000\text{ Hz}$:
  * $N = 1024$ ($\approx 21.3\text{ ms}$) detects frequencies $\ge 93.7\text{ Hz}$.
  * $N = 2048$ ($\approx 42.6\text{ ms}$) detects frequencies $\ge 46.8\text{ Hz}$ (ideal for flutes, vocals, and guitars).
  * $N = 4096$ ($\approx 85.3\text{ ms}$) detects frequencies $\ge 23.4\text{ Hz}$ (ideal for deep bass and snoring).

### 5. Hop Size ($H$) — *Output Update Rate*
The number of *new* samples collected before sliding the analysis window forward and running the calculation again (e.g., `256` or `512` samples).
* **Overlapping Windows:** With `Frame Size = 2048` and `Hop Size = 512`, the engine does not wait for $2048$ brand-new samples. Every time $512$ new samples arrive, it combines them with the previous $1536$ samples ($75\%$ overlap) and computes a fresh frequency.
* **Update Speed:** At $48,000\text{ Hz}$ with $H = 512$, you get $\frac{48000}{512} \approx 93.75\text{ updates/sec}$ (one result every $10.6\text{ ms}$).

### 6. Smoothing Window — *Median Filter*
A post-processing buffer that stores the last $K$ frequency readings (e.g., `3` to `5` hops), sorts them, and outputs the **exact middle (median) value**.
* **Why Median instead of Mean (Average)?** If you play a steady $392\text{ Hz}$ note and a 1-frame breath glitch causes `[392, 393, 784, 391, 392]`, an average would jump to $470\text{ Hz}$, whereas sorting gives `[391, 392, 392, 393, 784]` and outputs the exact clean **$392\text{ Hz}$**.
* **Trade-off:** Values of `3`–`5` remove jitter with virtually zero lag. Values above `10` create noticeable delay during fast note transitions.

### 7. YIN First-Dip Threshold ($0.05\text{--}0.40$)
A strictness cutoff used to distinguish the true fundamental frequency from harmonics (overtones).
* When you play $392\text{ Hz}$ on a flute, its double frequency ($784\text{ Hz}$, one octave higher) also resonates faintly in the sound wave.
* YIN assigns every candidate period $\tau$ a normalized error score between $0.0$ (perfectly periodic wave) and $1.0$ (pure noise).
* **Low Threshold (`0.10`–`0.15`):** Strict. Ignores weak harmonic dips (like $784\text{ Hz}$ with error $0.22$) and locks onto the true fundamental ($392\text{ Hz}$ with error $0.04$), preventing octave jumps.
* **High Threshold (`0.30`–`0.40`):** Permissive. Useful for noisy, rough signals like snoring, where error scores rarely drop below $0.20$.

### 8. Clarity (Confidence Score)
A value from `0.000` to `1.000` representing how periodic and clean the detected pitch is ($\text{Clarity} = 1 - d'(\tau_{\text{best}})$).
* **Musical tones (Flute, Singing, Guitar):** Typically score **$0.80\text{--}0.99$**.
* **Snoring / Rough Vocal Fry:** Typically score **$0.20\text{--}0.55$**.
* **Room Silence / Fan Noise:** Scores **$0.10\text{--}0.45$** with very low loudness. The Tuner UI uses a gate (`clarity > 0.70 && rms > 0.005`) to display `—` during silence so random room noise does not make numbers dance.

### 9. RMS Loudness & $\text{dBFS}$
* **RMS (Root Mean Square):** Measures the average acoustic energy of the current audio frame:
  $$\text{RMS} = \sqrt{\frac{1}{N} \sum_{i=0}^{N-1} x[i]^2}$$
  Values range from `0.000` (digital silence) to `1.000` (maximum full-scale signal).
* **$\text{dBFS}$ (Decibels Full Scale):** Logarithmic loudness relative to the digital clipping ceiling ($0\text{ dBFS}$):
  $$\text{dBFS} = 20 \log_{10}(\text{RMS})$$
  Quiet room noise typically sits around $-55\text{ dBFS}$ to $-45\text{ dBFS}$, while normal flute playing sits around $-25\text{ dBFS}$ to $-10\text{ dBFS}$.

---

## How the YIN Algorithm Works

Unlike simple zero-crossing detectors (which fail on complex waveforms) or raw FFTs (which lack low-frequency resolution), the **YIN algorithm** (de Cheveigné & Kawahara, 2002) estimates fundamental frequency in 4 stages:

1. **Difference Function $d(\tau)$:** Compares the audio frame against a time-shifted copy of itself for every lag $\tau$:
   $$d(\tau) = \sum_{j=0}^{W-1} (x[j] - x[j + \tau])^2$$
2. **Cumulative Mean Normalized Difference Function (CMNDF) $d'(\tau)$:** Normalizes $d(\tau)$ by its running average so that zero-lag ($\tau = 0$) does not falsely trigger and amplitude variations do not bias the result:
   $$d'(\tau) = \begin{cases} 1, & \tau = 0 \\ \dfrac{d(\tau)}{\frac{1}{\tau} \sum_{j=1}^{\tau} d(j)}, & \tau > 0 \end{cases}$$
3. **Absolute Thresholding (First-Dip Search):** Scans lags from high frequency to low frequency and picks the **first** local minimum where $d'(\tau) < \text{threshold}$.
4. **Parabolic Interpolation:** Fits a parabola through $d'(\tau - 1)$, $d'(\tau)$, and $d'(\tau + 1)$ to find the fractional lag $\tau_{\text{exact}}$, yielding sub-$\text{Hz}$ precision ($f = \frac{f_s}{\tau_{\text{exact}}}$).

---

## Music Theory & Flute Acoustics Guide

### Why "Tuned to $440\text{ Hz}$" Does Not Mean Every Flute's *Sa* is $440\text{ Hz}$
When an instrument is advertised as *"Tuned to $440\text{ Hz}$"*, it means the instrument is calibrated to the **International Concert Pitch Standard** where **$A_4 = 440.00\text{ Hz}$**, and all other notes follow equal temperament relative to $A_4$:

| Instrument | Note Played | Standard Pitch ($\text{Hz}$) | Indian Sargam Equivalent |
| :--- | :--- | :--- | :--- |
| **G Base Bansuri** | *Sa* (3 upper holes closed) | **$G_4 = 392.00\text{ Hz}$** *(Mandra $G_3 = 196.00\text{ Hz}$)* | **Sa** (when Root = `G`) |
| **G Base Bansuri** | *Re* (2 upper holes closed) | **$A_4 = 440.00\text{ Hz}$** | **Re** (when Root = `G`) |
| **C Natural Flute** | *Sa* (3 upper holes closed) | **$C_5 = 523.25\text{ Hz}$** *(Mandra $C_4 = 261.63\text{ Hz}$)* | **Sa** (when Root = `C`) |
| **C Natural Flute** | *Dha* (5 upper holes closed) | **$A_4 = 440.00\text{ Hz}$** | **Dha** (when Root = `C`) |

### Temperature & Breath Pressure Drift
Wind instruments are sensitive to air physics because the speed of sound $c$ changes with air temperature inside the tube ($f = \frac{c}{\lambda}$):
* **Cold Weather:** Cold air slows sound waves down ($\approx 0.6\text{ m/s}$ per $1^\circ\text{C}$ drop), causing a cold PVC or bamboo flute to play **$10\text{--}20\text{ cents}$ flat** (lower $\text{Hz}$).
* **Warm-Up Effect:** Blowing warm air through the flute or warming the head-joint with your hands raises internal air temperature and brings the pitch back up to concert standard.
* **Embouchure & Blowing Speed:** Blowing harder raises pitch slightly (sharp); blowing softer lowers pitch (flat).

### Logarithmic Cents & Movable Indian Sargam
Musical intervals are logarithmic, not linear. Each octave is divided into $12$ semitones, and each semitone is divided into **$100\text{ cents}$**:
$$\text{midi}_{\text{exact}} = 69 + 12 \log_2\left(\frac{f}{440.0}\right)$$
$$\text{cents} = \text{round}\big((\text{midi}_{\text{exact}} - \text{round}(\text{midi}_{\text{exact}})) \times 100\big)$$
* Every note spans a **$-50\text{ cents}$ to $+50\text{ cents}$** range around its center frequency.
* The Tuner UI highlights **$-15\text{ cents}$ to $+15\text{ cents}$** as the green **IN TUNE** zone.
* Because Western notes ($C, C\#, D\dots$) have fixed frequencies while Indian Sargam ($Sa, Re, Ga\dots$) shifts depending on the flute's scale, selecting your **Root `Sa`** offsets the Western semitone index dynamically:
  $$\text{sargamIndex} = (\text{westernIndex} - \text{saRootIndex} + 12) \bmod 12$$

---

## Snore Detection Logic

Snoring is an irregular, low-frequency turbulent vibration rather than a clean musical tone. Switching to **Snore Detection Mode** automatically reconfigures the engine:
1. **DSP Reconfiguration:** Sets `Frame Size = 4096`, $f_{\min} = 25\text{ Hz}$, and `YIN Threshold = 0.30` to capture deep palatal rumbles.
2. **Adaptive Noise Floor:** Continuously tracks ambient room/fan noise using an exponential moving average (`baselineRms = baselineRms * 0.96 + rms * 0.04`).
3. **Burst Duration Validation:** Flags a snore only when RMS loudness spikes above $\max(0.020,\ 2.8 \times \text{baselineRms})$ within $25\text{--}300\text{ Hz}$ and sustains for **$250\text{ ms}$ to $3000\text{ ms}$**—filtering out both continuous fan hum and brief clicks.

---

## Hardware & Algorithm Limitations

* **High Frequencies ($> 8,000\text{ Hz}$):** At $48,000\text{ Hz}$ sample rate, an $8,000\text{ Hz}$ wave spans only $\tau = \frac{48000}{8000} = 6\text{ samples}$ per cycle. Because parabolic interpolation estimates the true peak from discrete integer lags, frequencies above $8,000\text{ Hz}$ exhibit a slight ($\approx 1\%$) interpolation offset.
* **Ultrasonic Range ($16,000\text{--}20,000\text{ Hz}$):** Consumer laptop and smartphone microphones/speakers apply anti-aliasing filters that attenuate frequencies above $16\text{ kHz}$, and time-domain YIN requires at least $4\text{ samples/cycle}$ ($\le 12\text{ kHz}$ at $48\text{ kHz}$). All musical instruments, vocals, flutes, and snoring sit well below **$4,500\text{ Hz}$**, where time-domain YIN provides sub-$\text{Hz}$ accuracy.

---

## Recommended Parameter Presets

| Use Case | Mode | Frame Size | Hop Size | Smoothing | YIN Threshold |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Bansuri / Singing / Guitar** | Tuner | `2048` | `512` | `3` | `0.15` |
| **Deep *Om* Chanting / Bass** | Tuner | `4096` | `512` | `4` | `0.15` |
| **Fast Melodies / Pitch Glides** | Tuner | `1024` | `256` | `1` or `2` | `0.15` |
| **Sleep / Snore Monitoring** | Snore | `4096` | `512` | `3` | `0.30` |

---

## C++ WebAssembly Bridge API

The C++ core exports the following `extern "C"` functions to JavaScript:

| Function | Signature | Description |
| :--- | :--- | :--- |
| `_wasm_init` | `(sampleRate, frameSize, hopSize, minFreq, maxFreq, threshold, smoothing)` | Initializes or reconfigures the YIN ring buffer and analysis parameters. |
| `_wasm_push_audio` | `(floatPtr, numSamples)` | Pushes a chunk of `Float32` PCM samples from `Module.HEAPF32` into the engine. |
| `_wasm_get_freq` | `() -> float` | Returns the latest median-filtered frequency in $\text{Hz}$. |
| `_wasm_get_clarity` | `() -> float` | Returns the periodicity confidence score (`0.0` to `1.0`). |
| `_wasm_get_rms` | `() -> float` | Returns the linear RMS loudness of the latest frame. |
| `_wasm_get_frame_index` | `() -> int` | Returns a monotonically increasing counter incremented on each completed hop. |
| `_wasm_get_compute_us` | `() -> double` | Returns the C++ execution time of the last hop in microseconds ($\mu\text{s}$). |

---

## Building & Running Locally

### 1. Compile C++ to WebAssembly (Emscripten)
Ensure the [Emscripten SDK](https://emscripten.org/) (`em++`) is activated in your terminal, then compile with `-O3` optimization:

```bash
em++ -O3 -std=c++17 sound_freq_engine.cpp wasm_bridge.cpp \
  -s WASM=1 \
  -s EXPORTED_FUNCTIONS='["_malloc","_free","_wasm_init","_wasm_push_audio","_wasm_get_freq","_wasm_get_clarity","_wasm_get_rms","_wasm_get_frame_index","_wasm_get_compute_us"]' \
  -s EXPORTED_RUNTIME_METHODS='["HEAPF32"]' \
  -o sfe_wasm.js
```

### 2. Serve Over Localhost
Because browsers restrict `AudioWorklet` and `.wasm` streaming on `file://` URLs, serve the directory using any local static HTTP server:

```bash
python3 -m http.server 8080
```

Open `http://localhost:8080` in your browser, click **Start Live Mic**, and grant microphone permission.