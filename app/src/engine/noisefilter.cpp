// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Nakildias <nakildiaspro@gmail.com>

#include "noisefilter.h"

#include "dspprobe.h"
#include "filterhost.h"
#include "frameadapter.h"
#include "rtsched.h"

#include <pipewire/pipewire.h>
#include <pipewire/filter.h>
#include <spa/param/latency-utils.h>
#include <spa/pod/builder.h>

#include <atomic>
#include <array>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <cerrno>
#include <cstdio>
#include <ctime>

namespace waveline {
namespace {

// Both engines are trained for 48 kHz and this is not configurable.
constexpr uint32_t kRate = 48000;

struct PortData {
    // pw_filter stores per-port user data here; we only need the tag.
    uint32_t unused = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// DeepFilterNet off the audio thread.
//
// DeepFilterNet is a neural network. It averages ~0.45 ms a cycle, but its
// running time is not bounded: while a game is loading (gigabytes of textures
// moving through memory) the same frame was measured taking up to ~15 ms --
// on its own real-time thread, on a CPU core nothing else was allowed to use,
// with no page faults and no helper threads involved. Against a 10.7 ms cycle
// that is a missed deadline, and because the microphone feeds both mixes the
// whole graph loses the cycle with it: PipeWire logs a graph xrun on the
// output device naming this node as the only stage still running, and every
// output cuts. 1-2 cuts per game launch with DeepFilterNet, 0 with RNNoise or
// with suppression off.
//
// So with DeepFilterNet the audio callback never runs the network. It copies
// the input into a lock-free queue and takes denoised audio out of another;
// a worker thread does the inference in between. The output queue is kept
// kDecoupleSlack frames deeper than the inline path would be, and that slack
// is what absorbs a slow frame: the worker can fall behind by up to 20 ms
// before anything is lost, and if it falls behind further only this
// microphone misses a block -- never the mix. Cost: +20 ms on the denoised
// signal. RNNoise is bounded and cheap (worst case ~1.5 ms under the same
// load) and keeps the inline path with no added delay.
constexpr uint32_t kDecoupleSlack = 960;  // frames; 20 ms at 48 kHz

// Single producer, single consumer. Capacity is a power of two; indices are
// free-running and masked. Both sides wait-free.
class SpscRing {
public:
    void configure(size_t capacityPow2) {
        buf_.assign(capacityPow2, 0.0f);
        mask_ = capacityPow2 - 1;
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
    }
    size_t size() const {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }
    // Producer.
    bool push(const float *src, size_t n) {
        const size_t h = head_.load(std::memory_order_relaxed);
        const size_t t = tail_.load(std::memory_order_acquire);
        if (buf_.size() - (h - t) < n) return false;
        for (size_t i = 0; i < n; ++i) buf_[(h + i) & mask_] = src[i];
        head_.store(h + n, std::memory_order_release);
        return true;
    }
    // Consumer.
    bool pop(float *dst, size_t n) {
        const size_t t = tail_.load(std::memory_order_relaxed);
        const size_t h = head_.load(std::memory_order_acquire);
        if (h - t < n) return false;
        for (size_t i = 0; i < n; ++i) dst[i] = buf_[(t + i) & mask_];
        tail_.store(t + n, std::memory_order_release);
        return true;
    }
    // Consumer: throw away everything currently queued.
    void drain() {
        tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    std::vector<float> buf_;
    size_t mask_ = 0;
    std::atomic<size_t> head_{0};
    std::atomic<size_t> tail_{0};
};

struct NoiseFilter::Impl {
    pw_thread_loop *loop = nullptr;
    pw_filter *filter = nullptr;
    spa_hook listener{};
    DspMeter meter;
    struct Channel {
        PortData *inPort = nullptr;
        PortData *outPort = nullptr;
        std::unique_ptr<Denoiser> denoiser;
        FrameAdapter adapter;
        bool resetPending = true;

        // Decoupled (DeepFilterNet) path. toWorker: audio thread -> worker;
        // fromWorker: worker -> audio thread. frameIn/frameOut/fill belong to
        // the worker alone; primed belongs to the audio thread alone.
        SpscRing toWorker;
        SpscRing fromWorker;
        std::vector<float> frameIn;
        std::vector<float> frameOut;
        size_t fill = 0;
        bool primed = false;
    };
    std::array<Channel, 2> channel;
    int channels = 1;

    // Held for the whole of the DSP section of the callback, and taken by
    // setEngine() while it swaps. The callback try_locks and falls back to
    // passthrough rather than blocking the data thread on a load that can take
    // a second (DeepFilterNet unpacks an ONNX archive).
    std::mutex engineLock;
    std::atomic<NoiseEngine> engine{NoiseEngine::RnNoise};
    int frame = 480;


    std::atomic<bool> enabled{true};
    std::atomic<bool> idle{false};

    bool processing() const {
        return enabled.load(std::memory_order_relaxed) &&
               !idle.load(std::memory_order_relaxed);
    }
    void updateLatency() {
        meter.setLatencyFrames(processing() ? static_cast<uint32_t>(frame) + addedDelay() : 0);
    }
    std::atomic<float> speechProb{0.0f};
    std::atomic<float> inRms{0.0f};
    std::atomic<float> outRms{0.0f};

    // ---- the DeepFilterNet worker (see kDecoupleSlack) ----
    std::thread worker;
    sem_t wake{};
    bool wakeReady = false;
    std::atomic<bool> quit{false};
    // Serialises the worker's use of the denoisers against setEngine()'s swap.
    // Never taken by the audio thread.
    std::mutex workerLock;
    // A reset is requested by the audio thread bumping resetGen; the worker
    // empties its side and answers by copying it into resetAck. Until the two
    // match, the audio thread outputs silence and queues nothing.
    std::atomic<uint32_t> resetGen{1};
    std::atomic<uint32_t> resetAck{0};
    bool decoupledLast = false;     // audio thread only
    uint32_t drainedGen = 0;        // audio thread only
    std::atomic<uint32_t> late{0};  // blocks the worker failed to deliver in time
    std::string name;

    static bool decoupled(NoiseEngine e) { return e == NoiseEngine::DeepFilterNet; }
    uint32_t addedDelay() const {
        return decoupled(engine.load(std::memory_order_relaxed)) ? kDecoupleSlack : 0;
    }
};

namespace {

// The audio-thread half of the decoupled path: queue the input, hand back
// whatever the worker has finished, never wait.
void processDecoupled(NoiseFilter::Impl *d, uint32_t n, double &inputEnergy,
                      double &outputEnergy) {
    // Engine switch, bypass, or a missing buffer since last time: start over.
    bool reset = !d->decoupledLast;
    for (int ch = 0; ch < d->channels; ++ch) reset = reset || d->channel[ch].resetPending;
    d->decoupledLast = true;
    if (reset) {
        d->resetGen.fetch_add(1, std::memory_order_acq_rel);
        for (int ch = 0; ch < d->channels; ++ch) {
            d->channel[ch].resetPending = false;
            d->channel[ch].primed = false;
        }
    }
    const uint32_t gen = d->resetGen.load(std::memory_order_relaxed);
    const bool settled = d->resetAck.load(std::memory_order_acquire) == gen;
    if (settled && d->drainedGen != gen) {
        // Whatever the worker finished before it acknowledged belongs to the
        // audio before the reset. Nothing newer can exist yet: no input has
        // been queued since.
        for (int ch = 0; ch < d->channels; ++ch) d->channel[ch].fromWorker.drain();
        d->drainedGen = gen;
    }
    // Output is only usable once both channels have it, so stereo stays aligned.
    const size_t target = static_cast<size_t>(d->frame) + kDecoupleSlack;
    bool queued = false;
    bool primed = true, ready = true;
    for (int ch = 0; ch < d->channels; ++ch) {
        auto &c = d->channel[ch];
        if (!settled) { c.fromWorker.drain(); continue; }
        if (!c.primed && c.fromWorker.size() >= target) c.primed = true;
        primed = primed && c.primed;
        ready = ready && c.fromWorker.size() >= n;
    }
    bool wasLate = false;
    for (int ch = 0; ch < d->channels; ++ch) {
        auto &c = d->channel[ch];
        auto *in = static_cast<float *>(pw_filter_get_dsp_buffer(c.inPort, n));
        auto *out = static_cast<float *>(pw_filter_get_dsp_buffer(c.outPort, n));
        if (!out) { c.resetPending = true; continue; }
        if (!in) {
            std::memset(out, 0, n * sizeof(float));
            c.resetPending = true;
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) inputEnergy += double(in[i]) * in[i];
        if (settled) {
            if (c.toWorker.push(in, n)) queued = true;
            else c.resetPending = true;  // the worker is gone or wedged; start over
        }
        if (settled && primed && ready) {
            c.fromWorker.pop(out, n);
        } else {
            std::memset(out, 0, n * sizeof(float));
            if (settled && primed && !ready) {
                // Primed and still empty: the worker is later than the slack.
                // Refill to the full depth before playing again rather than
                // stuttering block by block.
                c.primed = false;
                wasLate = true;
            }
        }
        for (uint32_t i = 0; i < n; ++i) outputEnergy += double(out[i]) * out[i];
    }
    if (wasLate) d->late.fetch_add(1, std::memory_order_relaxed);
    if (queued || !settled) sem_post(&d->wake);
}

void onProcess(void *userdata, spa_io_position *position) {
    auto *d = static_cast<NoiseFilter::Impl *>(userdata);
    DspScope probe(d->meter, position);
    const uint32_t n = position->clock.duration;
    if (d->processing() && d->wakeReady &&
        NoiseFilter::Impl::decoupled(d->engine.load(std::memory_order_relaxed))) {
        double inputEnergy = 0, outputEnergy = 0;
        processDecoupled(d, n, inputEnergy, outputEnergy);
        const double samples = double(n) * d->channels;
        d->inRms.store(samples ? float(std::sqrt(inputEnergy / samples)) : 0, std::memory_order_relaxed);
        d->outRms.store(samples ? float(std::sqrt(outputEnergy / samples)) : 0, std::memory_order_relaxed);
        return;  // speechProb is stored by the worker
    }
    if (d->decoupledLast) {
        // Leaving the decoupled path: the inline adapter starts clean.
        d->decoupledLast = false;
        for (int ch = 0; ch < d->channels; ++ch) d->channel[ch].resetPending = true;
    }
    std::unique_lock<std::mutex> lk(d->engineLock, std::try_to_lock);
    const bool process = lk.owns_lock() && d->processing();
    double inputEnergy = 0, outputEnergy = 0;
    float speech = 0;
    for (int ch = 0; ch < d->channels; ++ch) {
        auto &c = d->channel[ch];
        auto *in = static_cast<float *>(pw_filter_get_dsp_buffer(c.inPort, n));
        auto *out = static_cast<float *>(pw_filter_get_dsp_buffer(c.outPort, n));
        if (!out) { c.resetPending = true; continue; }
        if (!in) {
            std::memset(out, 0, n * sizeof(float));
            c.resetPending = true;
            continue;
        }
        for (uint32_t i = 0; i < n; ++i) inputEnergy += double(in[i]) * in[i];
        if (!process || !c.denoiser) {
            if (out != in) std::memcpy(out, in, n * sizeof(float));
            c.resetPending = true;
        } else {
            if (c.resetPending) { c.adapter.reset(); c.resetPending = false; }
            c.adapter.process(in, out, n, [&](const float *frameIn, float *frameOut) {
                speech = std::max(speech, c.denoiser->processFrame(frameIn, frameOut));
            });
        }
        for (uint32_t i = 0; i < n; ++i) outputEnergy += double(out[i]) * out[i];
    }
    const double samples = double(n) * d->channels;
    d->inRms.store(samples ? float(std::sqrt(inputEnergy / samples)) : 0, std::memory_order_relaxed);
    d->outRms.store(samples ? float(std::sqrt(outputEnergy / samples)) : 0, std::memory_order_relaxed);
    d->speechProb.store(speech, std::memory_order_relaxed);
}

// The worker: real-time, one step below the audio threads so it never delays
// them, and woken by the audio thread whenever there is new input.
void workerMain(NoiseFilter::Impl *d) {
    pthread_setname_np(pthread_self(), "waveline-dnn");
    if (realtimeEnabled()) {
        // Below the data loops PipeWire sets up (they run at 83-88 here), so
        // the graph always comes first. Falls back to ordinary scheduling if
        // the limit is lower; the slack still applies, only with less margin.
        rlimit lim{};
        getrlimit(RLIMIT_RTPRIO, &lim);
        const int prio = std::min<int>(80, static_cast<int>(lim.rlim_cur));
        if (prio > 0) {
            sched_param sp{};
            sp.sched_priority = prio;
            pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        }
    }
    uint32_t reportedLate = 0;
    while (!d->quit.load(std::memory_order_acquire)) {
        timespec until{};
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 200 * 1000 * 1000;
        if (until.tv_nsec >= 1000000000L) { until.tv_sec += 1; until.tv_nsec -= 1000000000L; }
        if (sem_timedwait(&d->wake, &until) != 0 && errno != ETIMEDOUT && errno != EINTR) continue;
        if (d->quit.load(std::memory_order_acquire)) break;

        const uint32_t late = d->late.load(std::memory_order_relaxed);
        if (late != reportedLate) {
            std::fprintf(stderr,
                         "waveline: %s: noise suppression fell more than 20 ms behind -- "
                         "the denoised microphone skipped a block (%u so far); "
                         "nothing else was affected\n",
                         d->name.c_str(), late);
            reportedLate = late;
        }

        std::lock_guard<std::mutex> lk(d->workerLock);
        const uint32_t gen = d->resetGen.load(std::memory_order_acquire);
        if (gen != d->resetAck.load(std::memory_order_relaxed)) {
            for (int ch = 0; ch < d->channels; ++ch) {
                d->channel[ch].toWorker.drain();
                d->channel[ch].fill = 0;
            }
            d->resetAck.store(gen, std::memory_order_release);
            continue;
        }

        const size_t frame = static_cast<size_t>(d->frame);
        for (;;) {
            // Gather a whole frame on every channel, then run them together so
            // a stereo pair stays sample-aligned.
            bool full = true;
            for (int ch = 0; ch < d->channels; ++ch) {
                auto &c = d->channel[ch];
                if (c.frameIn.size() != frame) { full = false; continue; }
                const size_t need = frame - c.fill;
                if (need && c.toWorker.pop(c.frameIn.data() + c.fill, need)) c.fill = frame;
                full = full && c.fill == frame;
            }
            if (!full) break;
            float speech = 0;
            for (int ch = 0; ch < d->channels; ++ch) {
                auto &c = d->channel[ch];
                if (c.denoiser)
                    speech = std::max(speech, c.denoiser->processFrame(c.frameIn.data(), c.frameOut.data()));
                else
                    std::copy(c.frameIn.begin(), c.frameIn.end(), c.frameOut.begin());
                c.fromWorker.push(c.frameOut.data(), frame);
                c.fill = 0;
            }
            d->speechProb.store(speech, std::memory_order_relaxed);
        }
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
// Only .process is needed; the rest of the event struct is optional.
const pw_filter_events kFilterEvents = {
    .version = PW_VERSION_FILTER_EVENTS,
    .process = onProcess,
};
#pragma GCC diagnostic pop

}  // namespace

NoiseFilter::NoiseFilter() : d_(std::make_unique<Impl>()) {}
NoiseFilter::~NoiseFilter() { stop(); }

int NoiseFilter::frameSize() { return 480; }

NoiseEngine NoiseFilter::engine() const {
    return d_->engine.load(std::memory_order_relaxed);
}

bool NoiseFilter::setEngine(NoiseEngine engine, std::string &error) {
    if (d_->channel[0].denoiser &&
        (d_->channels == 1 || d_->channel[1].denoiser) &&
        d_->engine.load(std::memory_order_relaxed) == engine) return true;

    // Build every channel and allocate its frame buffers on the control thread.
    // A failure leaves the old stereo pair intact; channels never share history.
    std::array<std::unique_ptr<Denoiser>, 2> next;
    std::array<FrameAdapter, 2> adapters;
    int frame = 0;
    for (int ch = 0; ch < d_->channels; ++ch) {
        next[ch] = makeDenoiser(engine, error);
        if (!next[ch]) return false;
        frame = next[ch]->frameSize();
        adapters[ch].configure(static_cast<std::size_t>(frame));
    }
    {
        // Both locks: the audio thread uses the inline path under engineLock,
        // the worker uses the decoupled one under workerLock.
        std::scoped_lock lk(d_->engineLock, d_->workerLock);
        for (int ch = 0; ch < d_->channels; ++ch) {
            auto &c = d_->channel[ch];
            c.denoiser.swap(next[ch]);
            std::swap(c.adapter, adapters[ch]);
            c.frameIn.assign(static_cast<size_t>(frame), 0.0f);
            c.frameOut.assign(static_cast<size_t>(frame), 0.0f);
            c.fill = 0;
        }
        d_->frame = frame;
    }
    // Old models/buffers are released outside the lock, on this thread.
    d_->engine.store(engine, std::memory_order_relaxed);
    // The delay this stage adds moved with the engine, so what the diagnostics
    // panel quotes has to move with it too -- unless it is switched off, in
    // which case it is bypassing and adding nothing whatever engine is loaded.
    d_->updateLatency();
    return true;
}

void NoiseFilter::setEnabled(bool on) {
    d_->enabled.store(on, std::memory_order_relaxed);
    // A switched-off denoiser takes the bypass path in onProcess: a memcpy,
    // no frame buffering, and therefore no delay at all. Reporting the frame
    // size regardless would put 10 ms of delay on every channel strip that has
    // ever had a noise filter built for it -- which is all of them -- and none
    // of those channels is paying it. What the panel quotes has to be what the
    // audio is actually going through, not what this stage could cost.
    d_->updateLatency();
}
bool NoiseFilter::enabled() const {
    return d_->enabled.load(std::memory_order_relaxed);
}

void NoiseFilter::setIdle(bool idle) {
    d_->idle.store(idle, std::memory_order_relaxed);
    d_->updateLatency();
}
bool NoiseFilter::idle() const {
    return d_->idle.load(std::memory_order_relaxed);
}

float NoiseFilter::speechProbability() const {
    return d_->speechProb.load(std::memory_order_relaxed);
}
float NoiseFilter::inputRms() const {
    return d_->inRms.load(std::memory_order_relaxed);
}
float NoiseFilter::outputRms() const {
    return d_->outRms.load(std::memory_order_relaxed);
}

bool NoiseFilter::start(const std::string &nodeName, const std::string &description,
                        std::string &error, bool asSource, NoiseEngine engine, int channels) {
    if (channels < 1 || channels > 2) { error = "noise filter supports 1 or 2 channels"; return false; }
    d_->channels = channels;
    d_->name = nodeName;
    pw_init(nullptr, nullptr);

    // A saved DeepFilterNet setting must not be able to stop the graph from
    // coming up on a machine where it is not installed, so failure here is
    // demoted to a fallback rather than an error.
    std::string engineError;
    if (!setEngine(engine, engineError) &&
        !setEngine(NoiseEngine::RnNoise, error))
        return false;

    // After setEngine, because d_->frame is whatever engine actually came up.
    // The only stage in the graph that adds real delay rather than only CPU:
    // it cannot emit anything until it has a whole frame to work on, which is
    // 10 ms on RNNoise and paid on any CPU. See dspprobe.h on why that is kept
    // apart from the time the callback spends.
    d_->meter.attach(nodeName, "Noise suppression",
                     d_->enabled.load(std::memory_order_relaxed)
                         ? static_cast<uint32_t>(d_->frame) + d_->addedDelay()
                         : 0);

    // The DeepFilterNet worker. Started whatever the engine is, so switching
    // to DeepFilterNet later needs nothing new; it sleeps while unused.
    // 16384 frames per queue is 341 ms: far beyond the 20 ms the path keeps.
    for (int ch = 0; ch < channels; ++ch) {
        d_->channel[ch].toWorker.configure(16384);
        d_->channel[ch].fromWorker.configure(16384);
    }
    if (sem_init(&d_->wake, 0, 0) == 0) {
        d_->quit.store(false, std::memory_order_release);
        d_->worker = std::thread(workerMain, d_.get());
        d_->wakeReady = true;
    }

    // The shared DSP connection, not one of this filter's own. See filterhost.h.
    if (!FilterHost::start(error)) return false;
    d_->loop = FilterHost::loop();
    if (!d_->loop) {
        error = "shared filter connection unavailable";
        return false;
    }

    pw_thread_loop_lock(d_->loop);

    // media.class Audio/Source makes it selectable anywhere a microphone is,
    // so the denoised mic is not locked inside this application.
    auto *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Filter",
        PW_KEY_MEDIA_ROLE, "DSP",
        PW_KEY_MEDIA_CLASS, asSource ? "Audio/Source" : "Stream/Filter/Audio",
        PW_KEY_NODE_NAME, nodeName.c_str(),
        PW_KEY_NODE_DESCRIPTION, description.c_str(),
        PW_KEY_NODE_AUTOCONNECT, "false",
        "audio.rate", "48000",
        "audio.channels", channels == 1 ? "1" : "2",
        "audio.position", channels == 1 ? "[ MONO ]" : "[ FL FR ]",
        "node.want-driver", "true",
        nullptr);

    d_->filter = pw_filter_new(FilterHost::core(), nodeName.c_str(), applyRealtimeProps(props));
    if (d_->filter)
        pw_filter_add_listener(d_->filter, &d_->listener, &kFilterEvents, d_.get());
    if (!d_->filter) {
        error = "pw_filter_new_simple failed";
        pw_thread_loop_unlock(d_->loop);
        return false;
    }

    for (int ch = 0; ch < channels; ++ch) {
        auto &c = d_->channel[ch];
        const char *inName = channels == 1 ? "input" : (ch == 0 ? "input_FL" : "input_FR");
        const char *outName = channels == 1 ? "output" : (ch == 0 ? "output_FL" : "output_FR");
        c.inPort = static_cast<PortData *>(pw_filter_add_port(
            d_->filter, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(PortData),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                              PW_KEY_PORT_NAME, inName, nullptr), nullptr, 0));
        c.outPort = static_cast<PortData *>(pw_filter_add_port(
            d_->filter, PW_DIRECTION_OUTPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(PortData),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                              PW_KEY_PORT_NAME, outName, nullptr), nullptr, 0));
        if (!c.inPort || !c.outPort) {
            error = "pw_filter_add_port failed";
            pw_thread_loop_unlock(d_->loop);
            return false;
        }
    }

    // Declare the processing latency so downstream consumers can compensate.
    uint8_t buffer[512];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_process_latency_info latency{};
    latency.ns = static_cast<uint64_t>(d_->frame + d_->addedDelay()) * SPA_NSEC_PER_SEC / kRate;
    const spa_pod *params[1] = {spa_process_latency_build(&b, SPA_PARAM_ProcessLatency,
                                                         &latency)};

    if (pw_filter_connect(d_->filter, PW_FILTER_FLAG_RT_PROCESS, params, 1) < 0) {
        error = "pw_filter_connect failed";
        pw_thread_loop_unlock(d_->loop);
        return false;
    }

    pw_thread_loop_unlock(d_->loop);

    return true;
}

void NoiseFilter::stopWorker() {
    // Only once the filter node is destroyed: the audio thread posts to wake.
    if (!d_->worker.joinable()) return;
    d_->quit.store(true, std::memory_order_release);
    sem_post(&d_->wake);
    d_->worker.join();
    d_->wakeReady = false;
    sem_destroy(&d_->wake);
}

void NoiseFilter::stop() {
    if (!d_) return;
    if (!d_->loop) {
        // start() can fail after attach() and before the loop exists. The
        // registration still has to go, or a stage nothing is running shows
        // up in the panel for as long as the process lives.
        d_->meter.detach();
        stopWorker();
        return;
    }
    pw_thread_loop_lock(d_->loop);
    if (d_->filter) { pw_filter_destroy(d_->filter); d_->filter = nullptr; }
    pw_thread_loop_unlock(d_->loop);
    stopWorker();
    // The loop and the connection are shared and outlive this filter; only the
    // node on them is ours to destroy. See filterhost.h.
    d_->loop = nullptr;
    // After the loop is gone, so nothing can still be inside the counters.
    d_->meter.detach();
    // After the loop is gone, so the process callback cannot be holding it.
    std::lock_guard<std::mutex> lk(d_->engineLock);
    for (auto &c : d_->channel) c.denoiser.reset();
}

}  // namespace waveline
