#include <fcntl.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/filter.h>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <spa/param/audio/format-utils.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "control.h"
#include "dsp/chain.h"
#include "exclude.h"
#include "ports.h"
#include "visualizer_cli.h"

#ifndef SA_VERSION
#define SA_VERSION "dev"
#endif

namespace {

constexpr const char* kSinkName = "serpantinum_sink";
constexpr const char* kOutputName = "serpantinum_output";
constexpr const char* kConfiguredKey = "default.configured.audio.sink";
constexpr const char* kResolvedKey = "default.audio.sink";
constexpr const char* kTargetObjectKey = "target.object";
constexpr const char* kTargetNodeKey = "target.node";
constexpr uint32_t kDefaultRate = 48000;
constexpr uint32_t kMaxBlockFrames = 32768;
constexpr time_t kGraphGraceSec = 1;

std::string envOr(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return v && *v ? v : fallback;
}

std::string home() { return envOr("HOME", "/tmp"); }

std::string socketPath() {
    const std::string runtime = envOr("XDG_RUNTIME_DIR", "");
    if (!runtime.empty()) return runtime + "/serpantinum-audio.sock";
    return "/tmp/serpantinum-audio-" + std::to_string(getuid()) + ".sock";
}

std::string runtimeDir() { return envOr("XDG_RUNTIME_DIR", "/tmp") + "/serpantinum"; }

std::string stateDir() { return envOr("XDG_STATE_HOME", home() + "/.local/state") + "/serpantinum"; }

void makeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    }
}

std::string jsonName(const char* value) {
    if (!value) return {};
    const char* key = std::strstr(value, "\"name\"");
    if (!key) return {};
    const char* open = std::strchr(key + 6, '"');
    if (!open) return {};
    const char* close = std::strchr(open + 1, '"');
    if (!close) return {};
    return std::string(open + 1, close);
}

int connectSocket(const std::string& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path.c_str());
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    timeval tv{1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return fd;
}

bool request(const std::string& line, std::string& reply) {
    const int fd = connectSocket(socketPath());
    if (fd < 0) return false;
    const std::string out = line + "\n";
    if (write(fd, out.data(), out.size()) != static_cast<ssize_t>(out.size())) {
        close(fd);
        return false;
    }
    reply.clear();
    char buf[512];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        reply.append(buf, n);
        if (reply.find('\n') != std::string::npos) break;
    }
    close(fd);
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r')) reply.pop_back();
    return true;
}

class Daemon {
public:
    Daemon() : work_(kMaxBlockFrames * 2) {}

    int run() {
        std::string reply;
        if (request("ping", reply)) {
            std::fprintf(stderr, "serpantinum-audio: already running\n");
            return 1;
        }

        pw_init(nullptr, nullptr);
        loop_ = pw_main_loop_new(nullptr);
        if (!loop_) return 1;
        pw_loop* loop = pw_main_loop_get_loop(loop_);
        pw_loop_add_signal(loop, SIGINT, onSignal, this);
        pw_loop_add_signal(loop, SIGTERM, onSignal, this);
        pw_loop_add_signal(loop, SIGHUP, onSignal, this);
        signal(SIGPIPE, SIG_IGN);

        context_ = pw_context_new(loop, nullptr, 0);
        core_ = context_ ? pw_context_connect(context_, nullptr, 0) : nullptr;
        if (!core_) {
            std::fprintf(stderr, "serpantinum-audio: cannot connect to PipeWire\n");
            return 1;
        }
        pw_core_add_listener(core_, &coreListener_, &coreEventsTable(), this);

        chain_.setSampleRate(kDefaultRate);
        sampleRate_ = kDefaultRate;
        loadState();
        pushParams();

        if (!openSocket(loop)) return 1;
        graceTimer_ = pw_loop_add_timer(loop, onGraceTimer, this);

        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        pw_registry_add_listener(registry_, &registryListener_, &registryEventsTable(), this);
        syncSeq_ = pw_core_sync(core_, PW_ID_CORE, 0);

        createSink();
        createFilter();

        pw_main_loop_run(loop_);

        shutdown();
        return 0;
    }

private:
    static void onSignal(void* data, int) { pw_main_loop_quit(static_cast<Daemon*>(data)->loop_); }

    static void onCoreDone(void* data, uint32_t id, int seq) {
        Daemon* self = static_cast<Daemon*>(data);
        if (id != PW_ID_CORE) return;
        if (seq == self->shutdownSeq_) self->shutdownDone_ = true;
        if (self->synced_ || seq != self->syncSeq_) return;
        if (++self->syncRounds_ < 2) {
            self->syncSeq_ = pw_core_sync(self->core_, PW_ID_CORE, 0);
            return;
        }
        self->synced_ = true;
        self->onSynced();
    }

    void onSynced() {
        if (metadata_ && configuredName_ == kSinkName)
            pw_metadata_set_property(metadata_, PW_ID_CORE, kConfiguredKey, nullptr, nullptr);
        refreshTarget();
        syncInternalLinks();
        syncOutputLinks();
        updateRouting();
    }

    static void onCoreError(void* data, uint32_t id, int, int res, const char* message) {
        if (id == PW_ID_CORE && res == -EPIPE) {
            std::fprintf(stderr, "serpantinum-audio: PipeWire connection lost: %s\n", message);
            pw_main_loop_quit(static_cast<Daemon*>(data)->loop_);
        }
    }

    void loadState() {
        std::ifstream f(stateDir() + "/audio.state");
        std::string line;
        if (f && std::getline(f, line)) sa::applyCommand(params_, line);
    }

    void saveState() {
        const std::string dir = stateDir();
        makeDirs(dir);
        const std::string tmp = dir + "/audio.state.tmp";
        {
            std::ofstream f(tmp, std::ios::trunc);
            f << sa::serialize(params_) << '\n';
        }
        rename(tmp.c_str(), (dir + "/audio.state").c_str());
    }

    void pushParams() {
        std::lock_guard<std::mutex> lock(paramLock_);
        pending_ = params_;
        hasPending_.store(true, std::memory_order_release);
    }

    bool openSocket(pw_loop* loop) {
        const std::string path = socketPath();
        unlink(path.c_str());
        listenFd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path.c_str());
        if (listenFd_ < 0 || bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            listen(listenFd_, 8) != 0) {
            std::fprintf(stderr, "serpantinum-audio: cannot bind %s\n", path.c_str());
            return false;
        }
        chmod(path.c_str(), 0600);
        socketSource_ = pw_loop_add_io(loop, listenFd_, SPA_IO_IN, false, onSocket, this);
        return true;
    }

    static void onSocket(void* data, int fd, uint32_t) { static_cast<Daemon*>(data)->serve(fd); }

    void serve(int listenFd) {
        const int fd = accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) return;
        pollfd pfd{fd, POLLIN, 0};
        std::string line;
        if (poll(&pfd, 1, 200) > 0) {
            char buf[512];
            const ssize_t n = read(fd, buf, sizeof buf - 1);
            if (n > 0) line.assign(buf, n);
        }
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.pop_back();
        const std::string reply = handle(line) + "\n";
        if (write(fd, reply.data(), reply.size()) < 0) {}
        close(fd);
    }

    std::string handle(const std::string& line) {
        if (line == "ping") return "ok";
        if (line == "quit") {
            pw_main_loop_quit(loop_);
            return "ok";
        }
        if (line == "status") {
            unsigned routed = 0;
            for (const auto& entry : streams_)
                if (entry.second.routed) ++routed;
            return "ok sink=" + std::string(kSinkName) + " target=" + (target_.empty() ? "-" : target_) +
                   " streams=" + std::to_string(routed) + " underruns=" + std::to_string(underruns_.load()) + " " +
                   sa::serialize(params_);
        }
        if (line == "get") return sa::serialize(params_);
        if (!sa::applyCommand(params_, line)) return "error";
        pushParams();
        saveState();
        return "ok";
    }

    static void onFilterProcess(void* data, spa_io_position* pos) { static_cast<Daemon*>(data)->process(pos); }

    static void onFilterState(void* data, pw_filter_state, pw_filter_state state, const char* error) {
        Daemon* self = static_cast<Daemon*>(data);
        if (state == PW_FILTER_STATE_ERROR) std::fprintf(stderr, "serpantinum-audio: filter error: %s\n", error);
        self->filterFailed_ = state == PW_FILTER_STATE_ERROR || state == PW_FILTER_STATE_UNCONNECTED;
        if (self->filterFailed_ && !self->shuttingDown_) self->unrouteAll();
        self->updateRouting();
    }

    static void queueEmpty(void* port, pw_buffer* b) {
        if (!b) return;
        if (b->buffer && b->buffer->n_datas > 0 && b->buffer->datas[0].chunk) {
            spa_chunk* c = b->buffer->datas[0].chunk;
            c->offset = 0;
            c->stride = sizeof(float);
            c->size = 0;
            c->flags = SPA_CHUNK_FLAG_EMPTY;
        }
        b->size = 0;
        pw_filter_queue_buffer(port, b);
    }

    void process(spa_io_position* pos) {
        if (!inFL_ || !inFR_ || !outFL_ || !outFR_) return;
        if (pos && pos->clock.rate.denom >= 8000 && pos->clock.rate.denom <= 384000 &&
            pos->clock.rate.denom != sampleRate_) {
            sampleRate_ = pos->clock.rate.denom;
            chain_.setSampleRate(sampleRate_);
        }

        pw_buffer* bInL = pw_filter_dequeue_buffer(inFL_);
        pw_buffer* bInR = pw_filter_dequeue_buffer(inFR_);
        pw_buffer* bOutL = pw_filter_dequeue_buffer(outFL_);
        pw_buffer* bOutR = pw_filter_dequeue_buffer(outFR_);
        if (!bInL || !bInR || !bOutL || !bOutR) {
            if (bInL) pw_filter_queue_buffer(inFL_, bInL);
            if (bInR) pw_filter_queue_buffer(inFR_, bInR);
            queueEmpty(outFL_, bOutL);
            queueEmpty(outFR_, bOutR);
            return;
        }

        const spa_data& sL = bInL->buffer->datas[0];
        const spa_data& sR = bInR->buffer->datas[0];
        spa_data& dL = bOutL->buffer->datas[0];
        spa_data& dR = bOutR->buffer->datas[0];
        if (!sL.data || !sR.data || !sL.chunk || !sR.chunk || !dL.data || !dR.data || !dL.chunk || !dR.chunk) {
            pw_filter_queue_buffer(inFL_, bInL);
            pw_filter_queue_buffer(inFR_, bInR);
            queueEmpty(outFL_, bOutL);
            queueEmpty(outFR_, bOutR);
            return;
        }

        const uint32_t offL = SPA_MIN(sL.chunk->offset, sL.maxsize);
        const uint32_t offR = SPA_MIN(sR.chunk->offset, sR.maxsize);
        const uint32_t nInL = SPA_MIN(sL.chunk->size, sL.maxsize - offL) / sizeof(float);
        const uint32_t nInR = SPA_MIN(sR.chunk->size, sR.maxsize - offR) / sizeof(float);
        const uint32_t maxOut = SPA_MIN(dL.maxsize, dR.maxsize) / sizeof(float);
        const uint32_t frames = SPA_MIN(SPA_MAX(nInL, nInR), SPA_MIN(maxOut, kMaxBlockFrames));

        if (frames == 0) {
            pw_filter_queue_buffer(inFL_, bInL);
            pw_filter_queue_buffer(inFR_, bInR);
            queueEmpty(outFL_, bOutL);
            queueEmpty(outFR_, bOutR);
            return;
        }

        const bool emptyL = (sL.chunk->flags & SPA_CHUNK_FLAG_EMPTY) != 0;
        const bool emptyR = (sR.chunk->flags & SPA_CHUNK_FLAG_EMPTY) != 0;
        const float* pL = reinterpret_cast<const float*>(static_cast<const uint8_t*>(sL.data) + offL);
        const float* pR = reinterpret_cast<const float*>(static_cast<const uint8_t*>(sR.data) + offR);
        for (uint32_t i = 0; i < frames; ++i) {
            work_[2 * i] = (!emptyL && i < nInL) ? pL[i] : 0.0f;
            work_[2 * i + 1] = (!emptyR && i < nInR) ? pR[i] : 0.0f;
        }
        pw_filter_queue_buffer(inFL_, bInL);
        pw_filter_queue_buffer(inFR_, bInR);

        if (hasPending_.load(std::memory_order_acquire) && paramLock_.try_lock()) {
            chain_.setParams(pending_);
            hasPending_.store(false, std::memory_order_release);
            paramLock_.unlock();
        }
        chain_.process(work_.data(), frames);

        float* oL = static_cast<float*>(dL.data);
        float* oR = static_cast<float*>(dR.data);
        for (uint32_t i = 0; i < frames; ++i) {
            oL[i] = work_[2 * i];
            oR[i] = work_[2 * i + 1];
        }
        dL.chunk->offset = 0;
        dL.chunk->stride = sizeof(float);
        dL.chunk->size = frames * sizeof(float);
        dL.chunk->flags = 0;
        dR.chunk->offset = 0;
        dR.chunk->stride = sizeof(float);
        dR.chunk->size = frames * sizeof(float);
        dR.chunk->flags = 0;
        bOutL->size = frames;
        bOutR->size = frames;
        pw_filter_queue_buffer(outFL_, bOutL);
        pw_filter_queue_buffer(outFR_, bOutR);
    }

    void createSink() {
        pw_properties* props = pw_properties_new(
            "factory.name", "support.null-audio-sink",
            PW_KEY_NODE_NAME, kSinkName,
            PW_KEY_NODE_DESCRIPTION, "Serpantinum",
            PW_KEY_MEDIA_CLASS, "Audio/Sink",
            PW_KEY_NODE_VIRTUAL, "true",
            PW_KEY_PRIORITY_SESSION, "0",
            PW_KEY_MEDIA_NAME, "Serpantinum sink",
            PW_KEY_APP_NAME, "Serpantinum audio",
            PW_KEY_NODE_GROUP, "serpantinum-audio",
            PW_KEY_NODE_LINK_GROUP, "serpantinum-audio",
            PW_KEY_AUDIO_CHANNELS, "2",
            "audio.position", "[ FL FR ]",
            "monitor.passthrough", "true",
            "monitor.channel-volumes", "true",
            PW_KEY_OBJECT_LINGER, "false",
            nullptr);
        sinkProxy_ = static_cast<pw_proxy*>(
            pw_core_create_object(core_, "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &props->dict, 0));
        pw_properties_free(props);
        if (!sinkProxy_) std::fprintf(stderr, "serpantinum-audio: sink create failed\n");
    }

    void createFilter() {
        pw_properties* props = pw_properties_new(
            PW_KEY_NODE_NAME, kOutputName,
            PW_KEY_NODE_DESCRIPTION, "Serpantinum output",
            PW_KEY_MEDIA_CLASS, "Filter/Audio",
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Filter",
            PW_KEY_MEDIA_ROLE, "DSP",
            PW_KEY_MEDIA_NAME, "Serpantinum output",
            PW_KEY_APP_NAME, "Serpantinum audio",
            PW_KEY_NODE_GROUP, "serpantinum-audio",
            PW_KEY_NODE_LINK_GROUP, "serpantinum-audio",
            PW_KEY_NODE_PASSIVE, "true",
            nullptr);
        filterEvents_ = {};
        filterEvents_.version = PW_VERSION_FILTER_EVENTS;
        filterEvents_.process = onFilterProcess;
        filterEvents_.state_changed = onFilterState;
        filter_ = pw_filter_new(core_, kOutputName, props);
        if (!filter_) {
            std::fprintf(stderr, "serpantinum-audio: filter create failed\n");
            return;
        }
        pw_filter_add_listener(filter_, &filterListener_, &filterEvents_, this);
        inFL_ = pw_filter_add_port(
            filter_, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(int),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio", PW_KEY_PORT_NAME, "input_FL",
                              PW_KEY_AUDIO_CHANNEL, "FL", nullptr),
            nullptr, 0);
        inFR_ = pw_filter_add_port(
            filter_, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(int),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio", PW_KEY_PORT_NAME, "input_FR",
                              PW_KEY_AUDIO_CHANNEL, "FR", nullptr),
            nullptr, 0);
        outFL_ = pw_filter_add_port(
            filter_, PW_DIRECTION_OUTPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(int),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio", PW_KEY_PORT_NAME, "output_FL",
                              PW_KEY_AUDIO_CHANNEL, "FL", nullptr),
            nullptr, 0);
        outFR_ = pw_filter_add_port(
            filter_, PW_DIRECTION_OUTPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, sizeof(int),
            pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio", PW_KEY_PORT_NAME, "output_FR",
                              PW_KEY_AUDIO_CHANNEL, "FR", nullptr),
            nullptr, 0);
        if (pw_filter_connect(filter_, PW_FILTER_FLAG_RT_PROCESS, nullptr, 0) != 0)
            std::fprintf(stderr, "serpantinum-audio: filter connect failed\n");
    }

    struct ManagedLink {
        Daemon* self = nullptr;
        pw_proxy* proxy = nullptr;
        spa_hook listener{};
        spa_hook linkListener{};
        uint32_t outPort = SPA_ID_INVALID;
        uint32_t inPort = SPA_ID_INVALID;
        bool internal = false;
        int state = PW_LINK_STATE_INIT;
    };

    static void releaseLink(ManagedLink& link) {
        spa_hook_remove(&link.linkListener);
        spa_hook_remove(&link.listener);
        pw_proxy_destroy(link.proxy);
    }

    static void onLinkInfo(void* data, const pw_link_info* info) {
        ManagedLink* link = static_cast<ManagedLink*>(data);
        if (!info) return;
        if (info->state == PW_LINK_STATE_ERROR && link->state != PW_LINK_STATE_ERROR)
            std::fprintf(stderr, "serpantinum-audio: link error: %s\n", info->error ? info->error : "unknown");
        link->state = info->state;
        link->self->updateRouting();
    }

    static void onLinkError(void* data, int, int, const char* message) {
        ManagedLink* link = static_cast<ManagedLink*>(data);
        if (link->state != PW_LINK_STATE_ERROR)
            std::fprintf(stderr, "serpantinum-audio: link error: %s\n", message ? message : "unknown");
        link->state = PW_LINK_STATE_ERROR;
        link->self->updateRouting();
    }

    static void onLinkRemoved(void* data) {
        ManagedLink* link = static_cast<ManagedLink*>(data);
        Daemon* self = link->self;
        if (self->shuttingDown_) return;
        const bool internal = link->internal;
        auto& list = internal ? self->internalLinks_ : self->outputLinks_;
        for (auto it = list.begin(); it != list.end(); ++it) {
            if (it->get() != link) continue;
            releaseLink(*link);
            list.erase(it);
            if (internal) {
                self->linkedInternalSrc_ = {};
                self->linkedInternalDst_ = {};
            } else {
                self->linkedOutputSrc_ = {};
                self->linkedOutputDst_ = {};
                self->linkedTargetId_ = SPA_ID_INVALID;
            }
            self->updateRouting();
            return;
        }
    }

    std::unique_ptr<ManagedLink> createLink(uint32_t outNode, uint32_t outPort, uint32_t inNode, uint32_t inPort,
                                            bool internal) {
        pw_properties* props = pw_properties_new(
            PW_KEY_LINK_OUTPUT_NODE, std::to_string(outNode).c_str(),
            PW_KEY_LINK_OUTPUT_PORT, std::to_string(outPort).c_str(),
            PW_KEY_LINK_INPUT_NODE, std::to_string(inNode).c_str(),
            PW_KEY_LINK_INPUT_PORT, std::to_string(inPort).c_str(),
            PW_KEY_OBJECT_LINGER, "false",
            nullptr);
        pw_proxy* proxy = static_cast<pw_proxy*>(
            pw_core_create_object(core_, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props->dict, 0));
        pw_properties_free(props);
        if (!proxy) return nullptr;
        auto link = std::make_unique<ManagedLink>();
        link->self = this;
        link->proxy = proxy;
        link->outPort = outPort;
        link->inPort = inPort;
        link->internal = internal;
        pw_proxy_add_listener(proxy, &link->listener, &proxyEventsTable(), link.get());
        pw_link_add_listener(reinterpret_cast<pw_link*>(proxy), &link->linkListener, &linkEventsTable(), link.get());
        return link;
    }

    void clearLinks(std::vector<std::unique_ptr<ManagedLink>>& links) {
        if (links.empty()) return;
        for (auto& link : links) releaseLink(*link);
        links.clear();
        updateRouting();
    }

    bool dropLinksUsingPort(std::vector<std::unique_ptr<ManagedLink>>& links, uint32_t portId) {
        bool dropped = false;
        for (auto it = links.begin(); it != links.end();) {
            if ((*it)->outPort == portId || (*it)->inPort == portId) {
                releaseLink(**it);
                it = links.erase(it);
                dropped = true;
            } else {
                ++it;
            }
        }
        if (dropped) updateRouting();
        return dropped;
    }

    void syncInternalLinks() {
        if (ownId_ == SPA_ID_INVALID || filterId_ == SPA_ID_INVALID) return;
        const sa::StereoPorts src = sa::matchMonitorPorts(ports_, ownId_);
        const sa::StereoPorts dst = sa::matchInputPorts(ports_, filterId_, false);
        if (!src.valid() || !dst.valid()) return;
        if (internalLinks_.size() == 2 && linkedInternalSrc_ == src && linkedInternalDst_ == dst) return;
        clearLinks(internalLinks_);
        linkedInternalSrc_ = {};
        linkedInternalDst_ = {};
        auto l = createLink(ownId_, src.left, filterId_, dst.left, true);
        auto r = createLink(ownId_, src.right, filterId_, dst.right, true);
        if (l) internalLinks_.push_back(std::move(l));
        if (r) internalLinks_.push_back(std::move(r));
        if (internalLinks_.size() == 2) {
            linkedInternalSrc_ = src;
            linkedInternalDst_ = dst;
        }
    }

    void syncOutputLinks() {
        if (filterId_ == SPA_ID_INVALID || target_.empty()) {
            clearLinks(outputLinks_);
            linkedOutputSrc_ = {};
            linkedOutputDst_ = {};
            linkedTargetId_ = SPA_ID_INVALID;
            return;
        }
        uint32_t targetId = SPA_ID_INVALID;
        for (const auto& entry : sinks_)
            if (entry.second.name == target_) targetId = entry.first;
        if (targetId == SPA_ID_INVALID) {
            clearLinks(outputLinks_);
            linkedOutputSrc_ = {};
            linkedOutputDst_ = {};
            linkedTargetId_ = SPA_ID_INVALID;
            return;
        }
        const sa::StereoPorts src = sa::matchOutputPorts(ports_, filterId_);
        const sa::StereoPorts dst = sa::matchInputPorts(ports_, targetId, true);
        if (!src.valid() || !dst.valid()) return;
        if (outputLinks_.size() == 2 && linkedTargetId_ == targetId && linkedOutputSrc_ == src &&
            linkedOutputDst_ == dst)
            return;
        clearLinks(outputLinks_);
        linkedOutputSrc_ = {};
        linkedOutputDst_ = {};
        linkedTargetId_ = SPA_ID_INVALID;
        auto l = createLink(filterId_, src.left, targetId, dst.left, false);
        auto r = createLink(filterId_, src.right, targetId, dst.right, false);
        if (l) outputLinks_.push_back(std::move(l));
        if (r) outputLinks_.push_back(std::move(r));
        if (outputLinks_.size() == 2) {
            linkedOutputSrc_ = src;
            linkedOutputDst_ = dst;
            linkedTargetId_ = targetId;
        }
    }

    void publishTarget() {
        const std::string dir = runtimeDir();
        makeDirs(dir);
        const std::string tmp = dir + "/audio-target.tmp";
        uint32_t id = 0;
        for (const auto& entry : sinks_)
            if (entry.second.name == target_) id = entry.first;
        {
            std::ofstream f(tmp, std::ios::trunc);
            f << target_ << '\n';
            if (id) f << id << '\n';
        }
        rename(tmp.c_str(), (dir + "/audio-target").c_str());
    }

    static void onGlobal(void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props) {
        Daemon* self = static_cast<Daemon*>(data);
        if (!props) return;
        if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
            const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
            if (name && std::strcmp(name, "default") == 0 && !self->metadata_) {
                self->metadata_ = static_cast<pw_metadata*>(
                    pw_registry_bind(self->registry_, id, type, PW_VERSION_METADATA, 0));
                pw_metadata_add_listener(self->metadata_, &self->metadataListener_, &metadataEventsTable(), self);
                if (self->synced_) {
                    self->synced_ = false;
                    self->syncRounds_ = 1;
                    self->syncSeq_ = pw_core_sync(self->core_, PW_ID_CORE, 0);
                }
            }
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
            const char* nidStr = spa_dict_lookup(props, PW_KEY_NODE_ID);
            const char* dir = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
            if (!nidStr || !dir) return;
            sa::PortInfo pi;
            pi.id = id;
            pi.nodeId = static_cast<uint32_t>(std::strtoul(nidStr, nullptr, 10));
            if (const char* pidStr = spa_dict_lookup(props, PW_KEY_PORT_ID))
                pi.portId = static_cast<uint32_t>(std::strtoul(pidStr, nullptr, 10));
            if (const char* c = spa_dict_lookup(props, PW_KEY_AUDIO_CHANNEL)) pi.channel = c;
            pi.input = std::strcmp(dir, "in") == 0;
            pi.monitor = isTrue(spa_dict_lookup(props, PW_KEY_PORT_MONITOR));
            self->ports_[id] = pi;
            if (self->synced_) {
                if (pi.nodeId == self->ownId_ || pi.nodeId == self->filterId_) self->syncInternalLinks();
                if (pi.nodeId == self->filterId_ || self->sinks_.count(pi.nodeId)) self->syncOutputLinks();
            }
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
            const char* cls = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            const char* serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
            if (name && std::strcmp(name, kOutputName) == 0) {
                self->filterId_ = id;
                if (self->synced_) {
                    self->syncInternalLinks();
                    self->syncOutputLinks();
                }
                return;
            }
            if (!cls || !name) return;
            if (std::strcmp(cls, "Audio/Sink") == 0) {
                if (std::strcmp(name, kSinkName) == 0) {
                    self->ownId_ = id;
                    self->ownSerial_ = serial ? serial : "";
                    if (self->synced_) self->syncInternalLinks();
                    return;
                }
                const char* priority = spa_dict_lookup(props, PW_KEY_PRIORITY_SESSION);
                SinkInfo& sink = self->sinks_[id];
                sink.name = name;
                sink.serial = serial ? serial : "";
                sink.priority = priority ? std::atoi(priority) : 0;
                if (self->synced_) self->refreshTarget();
            } else if (std::strcmp(cls, "Stream/Output/Audio") == 0 && std::strcmp(name, kOutputName) != 0) {
                self->probe(id, type);
            }
        }
    }

    struct Probe {
        Daemon* self = nullptr;
        uint32_t id = 0;
        pw_proxy* proxy = nullptr;
        spa_hook listener{};
        bool decided = false;
    };

    void probe(uint32_t id, const char* type) {
        auto p = std::make_unique<Probe>();
        p->self = this;
        p->id = id;
        p->proxy = static_cast<pw_proxy*>(pw_registry_bind(registry_, id, type, PW_VERSION_NODE, 0));
        if (!p->proxy) return;
        pw_node_add_listener(reinterpret_cast<pw_node*>(p->proxy), &p->listener, &nodeEventsTable(), p.get());
        probes_[id] = std::move(p);
    }

    void dropProbe(uint32_t id) {
        auto it = probes_.find(id);
        if (it == probes_.end()) return;
        spa_hook_remove(&it->second->listener);
        pw_proxy_destroy(it->second->proxy);
        probes_.erase(it);
    }

    static void onNodeInfo(void* data, const pw_node_info* info) {
        Probe* p = static_cast<Probe*>(data);
        if (p->decided || !info || !info->props) return;
        p->decided = true;
        Daemon* self = p->self;
        if (!self->routable(info->props)) return;
        self->streams_[p->id] = {};
        if (self->synced_) self->route(p->id);
    }

    static bool isTrue(const char* value) { return value && (std::strcmp(value, "true") == 0 || std::strcmp(value, "1") == 0); }

    bool routable(const spa_dict* props) const {
        const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name && std::strcmp(name, kOutputName) == 0) return false;
        if (spa_dict_lookup(props, PW_KEY_NODE_LINK_GROUP)) return false;
        if (sa::isExcludedStream(spa_dict_lookup(props, PW_KEY_APP_NAME), spa_dict_lookup(props, PW_KEY_APP_PROCESS_BINARY),
                                 spa_dict_lookup(props, PW_KEY_MEDIA_ROLE)))
            return false;
        for (const char* key : {kTargetObjectKey, kTargetNodeKey, "node.target"}) {
            const char* target = spa_dict_lookup(props, key);
            if (target && !isOwnTarget(target) && !isCurrentOutput(target)) return false;
        }
        const char* autoconnect = spa_dict_lookup(props, PW_KEY_NODE_AUTOCONNECT);
        if (autoconnect && !isTrue(autoconnect)) return false;
        return !isTrue(spa_dict_lookup(props, "node.dont-move"));
    }

    bool isOwnTarget(const std::string& value) const {
        if (value.empty()) return false;
        return value == kSinkName || (!ownSerial_.empty() && value == ownSerial_) ||
               (ownId_ != SPA_ID_INVALID && value == std::to_string(ownId_));
    }

    static bool matchesSink(const std::string& value, uint32_t id, const std::string& name, const std::string& serial) {
        return !value.empty() && (value == name || value == std::to_string(id) || (!serial.empty() && value == serial));
    }

    bool isOtherSink(const std::string& value) const {
        for (const auto& entry : sinks_)
            if (matchesSink(value, entry.first, entry.second.name, entry.second.serial)) return true;
        return false;
    }

    bool isCurrentOutput(const std::string& value) const {
        if (target_.empty()) return false;
        for (const auto& entry : sinks_)
            if (entry.second.name == target_ && matchesSink(value, entry.first, entry.second.name, entry.second.serial))
                return true;
        return false;
    }

    static bool linksReady(const std::vector<std::unique_ptr<ManagedLink>>& links) {
        if (links.size() != 2) return false;
        for (const auto& link : links)
            if (link->state != PW_LINK_STATE_PAUSED && link->state != PW_LINK_STATE_ACTIVE) return false;
        return true;
    }

    bool graphReady() const {
        return !filterFailed_ && ownId_ != SPA_ID_INVALID && filterId_ != SPA_ID_INVALID &&
               linksReady(internalLinks_) && linksReady(outputLinks_);
    }

    // Streams move onto the sink only once the whole path to the output is up: sink, filter and every link
    // negotiated. If the path breaks and is not back within the grace period, routed streams go back to the
    // routing they had before, so they keep playing instead of falling silent inside the sink.
    void updateRouting() {
        if (!synced_ || shuttingDown_) return;
        if (graphReady()) {
            setGraceTimer(false);
            for (auto& entry : streams_) route(entry.first);
        } else {
            setGraceTimer(true);
        }
    }

    void setGraceTimer(bool armed) {
        if (!graceTimer_ || armed == graceArmed_) return;
        timespec value{kGraphGraceSec, 0};
        pw_loop_update_timer(pw_main_loop_get_loop(loop_), graceTimer_, armed ? &value : nullptr, nullptr, false);
        graceArmed_ = armed;
    }

    static void onGraceTimer(void* data, uint64_t) {
        Daemon* self = static_cast<Daemon*>(data);
        self->graceArmed_ = false;
        if (self->shuttingDown_ || self->graphReady()) return;
        self->unrouteAll();
        self->syncInternalLinks();
        self->syncOutputLinks();
    }

    void route(uint32_t id) {
        auto it = streams_.find(id);
        if (it == streams_.end() || !metadata_ || !graphReady()) return;
        StreamState& s = it->second;
        if (s.routed || s.pinned) return;
        const auto pinned = streamTargets_.find(id);
        if (pinned != streamTargets_.end() && isOtherSink(pinned->second)) {
            s.pinned = true;
            return;
        }
        s.routed = true;
        pw_metadata_set_property(metadata_, id, kTargetObjectKey, "Spa:String", kSinkName);
    }

    void unrouteAll() {
        if (!metadata_) return;
        for (auto& entry : streams_) {
            if (!entry.second.routed) continue;
            pw_metadata_set_property(metadata_, entry.first, kTargetObjectKey, nullptr, nullptr);
            entry.second.routed = false;
        }
    }

    void onStreamTarget(uint32_t subject, const char* value) {
        const std::string v = value ? value : "";
        if (v.empty()) {
            streamTargets_.erase(subject);
        } else {
            streamTargets_[subject] = v;
        }
        auto it = streams_.find(subject);
        if (it == streams_.end()) return;
        StreamState& s = it->second;
        if (isOwnTarget(v)) {
            s.routed = true;
            s.pinned = false;
            updateRouting();
        } else if (isOtherSink(v)) {
            s.routed = false;
            s.pinned = true;
        } else if (v.empty() && (s.routed || s.pinned)) {
            s.routed = false;
            s.pinned = false;
            if (synced_) route(subject);
        }
    }

    static void onGlobalRemove(void* data, uint32_t id) {
        Daemon* self = static_cast<Daemon*>(data);
        self->dropProbe(id);
        self->streams_.erase(id);
        self->streamTargets_.erase(id);
        if (self->ports_.erase(id) > 0) {
            if (self->dropLinksUsingPort(self->internalLinks_, id)) {
                self->linkedInternalSrc_ = {};
                self->linkedInternalDst_ = {};
                if (self->synced_) self->syncInternalLinks();
            }
            if (self->dropLinksUsingPort(self->outputLinks_, id)) {
                self->linkedOutputSrc_ = {};
                self->linkedOutputDst_ = {};
                self->linkedTargetId_ = SPA_ID_INVALID;
                if (self->synced_) self->syncOutputLinks();
            }
        }
        if ((id == self->ownId_ || id == self->filterId_) && !self->shuttingDown_) self->unrouteAll();
        if (id == self->ownId_) {
            self->ownId_ = SPA_ID_INVALID;
            self->ownSerial_.clear();
            self->clearLinks(self->internalLinks_);
            self->linkedInternalSrc_ = {};
            self->linkedInternalDst_ = {};
        }
        if (id == self->filterId_) {
            self->filterId_ = SPA_ID_INVALID;
            self->clearLinks(self->internalLinks_);
            self->clearLinks(self->outputLinks_);
            self->linkedInternalSrc_ = {};
            self->linkedInternalDst_ = {};
            self->linkedOutputSrc_ = {};
            self->linkedOutputDst_ = {};
            self->linkedTargetId_ = SPA_ID_INVALID;
        }
        auto it = self->sinks_.find(id);
        if (it == self->sinks_.end()) return;
        const std::string gone = it->second.name;
        self->sinks_.erase(it);
        if (gone == self->target_ && self->synced_) self->refreshTarget();
    }

    static int onMetadataProperty(void* data, uint32_t subject, const char* key, const char*, const char* value) {
        Daemon* self = static_cast<Daemon*>(data);
        if (!key) {
            if (subject != PW_ID_CORE) self->onStreamTarget(subject, nullptr);
            return 0;
        }
        if (subject != PW_ID_CORE) {
            if (std::strcmp(key, kTargetObjectKey) == 0 || std::strcmp(key, kTargetNodeKey) == 0)
                self->onStreamTarget(subject, value);
            return 0;
        }
        if (std::strcmp(key, kConfiguredKey) == 0) {
            self->configuredName_ = jsonName(value);
        } else if (std::strcmp(key, kResolvedKey) == 0) {
            self->defaultName_ = jsonName(value);
            if (self->synced_) self->refreshTarget();
        }
        return 0;
    }

    bool hasSink(const std::string& name) const {
        for (const auto& entry : sinks_)
            if (entry.second.name == name) return true;
        return false;
    }

    std::string bestSink() const {
        const SinkInfo* best = nullptr;
        for (const auto& entry : sinks_) {
            const SinkInfo& s = entry.second;
            if (!best || s.priority > best->priority ||
                (s.priority == best->priority && std::strtoull(s.serial.c_str(), nullptr, 10) >
                                                     std::strtoull(best->serial.c_str(), nullptr, 10)))
                best = &s;
        }
        return best ? best->name : std::string();
    }

    // Plays on the default output. When the default is this daemon's own sink, or there is no default at all,
    // the highest-priority real output is used instead. When the default output has just disappeared, the
    // output stays closed until WirePlumber announces the next default, so audio never lands on a device
    // the session manager would not have chosen.
    void refreshTarget() {
        std::string want;
        if (defaultName_.empty() || defaultName_ == kSinkName) {
            want = bestSink();
        } else if (hasSink(defaultName_)) {
            want = defaultName_;
        }
        if (want != target_) {
            target_ = want;
            linkedTargetId_ = SPA_ID_INVALID;
            publishTarget();
        }
        syncOutputLinks();
    }

    void shutdown() {
        shuttingDown_ = true;
        if (graceTimer_) {
            pw_loop_destroy_source(pw_main_loop_get_loop(loop_), graceTimer_);
            graceTimer_ = nullptr;
        }
        if (metadata_) {
            unrouteAll();
            shutdownDone_ = false;
            shutdownSeq_ = pw_core_sync(core_, PW_ID_CORE, 0);
            for (int i = 0; i < 20 && !shutdownDone_; ++i) pw_loop_iterate(pw_main_loop_get_loop(loop_), 50);
        }
        while (!probes_.empty()) dropProbe(probes_.begin()->first);
        clearLinks(outputLinks_);
        clearLinks(internalLinks_);
        if (filter_) {
            spa_hook_remove(&filterListener_);
            pw_filter_destroy(filter_);
            filter_ = nullptr;
        }
        if (sinkProxy_) {
            pw_proxy_destroy(sinkProxy_);
            sinkProxy_ = nullptr;
        }
        if (metadata_) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata_));
        if (registry_) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        if (socketSource_) pw_loop_destroy_source(pw_main_loop_get_loop(loop_), socketSource_);
        if (listenFd_ >= 0) close(listenFd_);
        unlink(socketPath().c_str());
        unlink((runtimeDir() + "/audio-target").c_str());
        if (core_) pw_core_disconnect(core_);
        if (context_) pw_context_destroy(context_);
        pw_main_loop_destroy(loop_);
        pw_deinit();
    }

    static const pw_core_events& coreEventsTable() {
        static const pw_core_events t = [] {
            pw_core_events e{};
            e.version = PW_VERSION_CORE_EVENTS;
            e.done = onCoreDone;
            e.error = onCoreError;
            return e;
        }();
        return t;
    }

    static const pw_registry_events& registryEventsTable() {
        static const pw_registry_events t = [] {
            pw_registry_events e{};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = onGlobal;
            e.global_remove = onGlobalRemove;
            return e;
        }();
        return t;
    }

    static const pw_node_events& nodeEventsTable() {
        static const pw_node_events t = [] {
            pw_node_events e{};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = onNodeInfo;
            return e;
        }();
        return t;
    }

    static const pw_metadata_events& metadataEventsTable() {
        static const pw_metadata_events t = [] {
            pw_metadata_events e{};
            e.version = PW_VERSION_METADATA_EVENTS;
            e.property = onMetadataProperty;
            return e;
        }();
        return t;
    }

    static const pw_proxy_events& proxyEventsTable() {
        static const pw_proxy_events t = [] {
            pw_proxy_events e{};
            e.version = PW_VERSION_PROXY_EVENTS;
            e.removed = onLinkRemoved;
            e.error = onLinkError;
            return e;
        }();
        return t;
    }

    static const pw_link_events& linkEventsTable() {
        static const pw_link_events t = [] {
            pw_link_events e{};
            e.version = PW_VERSION_LINK_EVENTS;
            e.info = onLinkInfo;
            return e;
        }();
        return t;
    }

    pw_main_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_registry* registry_ = nullptr;
    pw_metadata* metadata_ = nullptr;
    pw_proxy* sinkProxy_ = nullptr;
    pw_filter* filter_ = nullptr;
    void* inFL_ = nullptr;
    void* inFR_ = nullptr;
    void* outFL_ = nullptr;
    void* outFR_ = nullptr;
    spa_hook coreListener_{}, registryListener_{}, metadataListener_{}, filterListener_{};
    pw_filter_events filterEvents_{};
    spa_source* socketSource_ = nullptr;
    spa_source* graceTimer_ = nullptr;
    int listenFd_ = -1;

    struct StreamState {
        bool routed = false;
        bool pinned = false;
    };

    struct SinkInfo {
        std::string name;
        std::string serial;
        int priority = 0;
    };

    std::map<uint32_t, SinkInfo> sinks_;
    std::map<uint32_t, StreamState> streams_;
    std::map<uint32_t, std::unique_ptr<Probe>> probes_;
    std::map<uint32_t, std::string> streamTargets_;
    std::map<uint32_t, sa::PortInfo> ports_;
    std::vector<std::unique_ptr<ManagedLink>> internalLinks_;
    std::vector<std::unique_ptr<ManagedLink>> outputLinks_;
    sa::StereoPorts linkedInternalSrc_{};
    sa::StereoPorts linkedInternalDst_{};
    sa::StereoPorts linkedOutputSrc_{};
    sa::StereoPorts linkedOutputDst_{};
    std::string target_;
    std::string defaultName_;
    std::string configuredName_;
    uint32_t ownId_ = SPA_ID_INVALID;
    uint32_t filterId_ = SPA_ID_INVALID;
    uint32_t linkedTargetId_ = SPA_ID_INVALID;
    std::string ownSerial_;
    int syncSeq_ = -1;
    int syncRounds_ = 0;
    int shutdownSeq_ = -1;
    bool synced_ = false;
    bool shutdownDone_ = false;
    bool shuttingDown_ = false;
    bool filterFailed_ = false;
    bool graceArmed_ = false;

    std::vector<float> work_;
    uint32_t sampleRate_ = kDefaultRate;
    sa::Chain chain_;
    sa::Params params_;
    sa::Params pending_;
    std::mutex paramLock_;
    std::atomic<bool> hasPending_{false};
    std::atomic<unsigned> underruns_{0};
};

class VisualizerStream {
public:
    explicit VisualizerStream(const sa::VisualizerConfig& cfg) : cfg_(cfg) {}

    int run() {
        std::string error;
        if (!vis_.init(cfg_.options, error)) {
            std::fprintf(stderr, "serpantinum-audio: %s\n", error.c_str());
            return 64;
        }
        const sa::VisualizerOptions& o = vis_.options();
        in_.assign(vis_.inputSize(), 0.0);
        samplesPerFrame_ = o.sampleRate / o.framerate;
        highFramerate_ = samplesPerFrame_ < kBufferFrames;

        pw_init(nullptr, nullptr);
        loop_ = pw_main_loop_new(nullptr);
        if (!loop_) return 1;
        pw_loop* loop = pw_main_loop_get_loop(loop_);
        pw_loop_add_signal(loop, SIGINT, onSignal, this);
        pw_loop_add_signal(loop, SIGTERM, onSignal, this);
        signal(SIGPIPE, SIG_IGN);

        context_ = pw_context_new(loop, nullptr, 0);
        core_ = context_ ? pw_context_connect(context_, nullptr, 0) : nullptr;
        if (!core_) {
            std::fprintf(stderr, "serpantinum-audio: cannot connect to PipeWire\n");
            return 1;
        }
        coreEvents_.version = PW_VERSION_CORE_EVENTS;
        coreEvents_.error = onCoreError;
        pw_core_add_listener(core_, &coreListener_, &coreEvents_, this);

        timer_ = pw_loop_add_timer(loop, onTimer, this);
        if (!connect()) {
            std::fprintf(stderr, "serpantinum-audio: cannot connect the capture stream\n");
            status_ = 1;
        } else {
            wake();
            pw_main_loop_run(loop_);
        }

        if (stream_) {
            spa_hook_remove(&streamListener_);
            pw_stream_destroy(stream_);
        }
        if (timer_) pw_loop_destroy_source(loop, timer_);
        pw_core_disconnect(core_);
        pw_context_destroy(context_);
        pw_main_loop_destroy(loop_);
        pw_deinit();
        return status_;
    }

private:
    static constexpr int kBufferFrames = 512;

    bool connect() {
        const sa::VisualizerOptions& o = vis_.options();
        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Music", PW_KEY_NODE_NAME,
            "serpantinum_visualizer", PW_KEY_NODE_DESCRIPTION, "Serpantinum visualizer", PW_KEY_APP_NAME,
            "Serpantinum visualizer", PW_KEY_APP_ID, "serpantinum", PW_KEY_NODE_PASSIVE, "true", PW_KEY_NODE_VIRTUAL,
            "true", PW_KEY_STREAM_DONT_REMIX, "false", "channelmix.upmix", "true", nullptr);
        std::string source = cfg_.source;
        const std::string monitor = ".monitor";
        if (source.size() >= monitor.size() && source.compare(source.size() - monitor.size(), monitor.size(), monitor) == 0) {
            source.resize(source.size() - monitor.size());
            pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        }
        if (source == "auto") pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");
        else if (source != "auto_input") pw_properties_set(props, PW_KEY_TARGET_OBJECT, source.c_str());
        uint32_t quantum = 1;
        while (quantum < static_cast<uint32_t>(kBufferFrames * static_cast<long>(o.sampleRate) / 48000)) quantum <<= 1;
        pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%d", quantum, o.sampleRate);

        streamEvents_.version = PW_VERSION_STREAM_EVENTS;
        streamEvents_.process = onProcess;
        streamEvents_.state_changed = onState;
        stream_ = pw_stream_new(core_, "serpantinum-visualizer", props);
        if (!stream_) return false;
        pw_stream_add_listener(stream_, &streamListener_, &streamEvents_, this);

        uint8_t buffer[1024];
        spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
        spa_audio_info_raw info{};
        info.format = SPA_AUDIO_FORMAT_S16;
        info.rate = static_cast<uint32_t>(o.sampleRate);
        info.channels = sa::CavaCore::kChannels;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};
        return pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                                 static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                                 params, 1) == 0;
    }

    void quit(int status) {
        status_ = status;
        pw_main_loop_quit(loop_);
    }

    static void onSignal(void* data, int) { static_cast<VisualizerStream*>(data)->quit(0); }

    static void onCoreError(void* data, uint32_t id, int, int res, const char* message) {
        if (id != PW_ID_CORE || res != -EPIPE) return;
        std::fprintf(stderr, "serpantinum-audio: PipeWire connection lost: %s\n", message);
        static_cast<VisualizerStream*>(data)->quit(1);
    }

    static void onState(void* data, pw_stream_state, pw_stream_state state, const char* error) {
        VisualizerStream* self = static_cast<VisualizerStream*>(data);
        if (state == PW_STREAM_STATE_PAUSED) {
            self->resetInput();
        } else if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
            std::fprintf(stderr, "serpantinum-audio: capture stream %s%s%s\n",
                         state == PW_STREAM_STATE_ERROR ? "error" : "disconnected", error ? ": " : "", error ? error : "");
            self->quit(1);
        }
    }

    // Like cava when its stream pauses: fill the input with silence so the bars fall instead of freezing.
    void resetInput() {
        std::fill(in_.begin(), in_.end(), 0.0);
        count_ = static_cast<int>(in_.size());
        wake();
    }

    static void onProcess(void* data) { static_cast<VisualizerStream*>(data)->capture(); }

    void capture() {
        pw_buffer* b = pw_stream_dequeue_buffer(stream_);
        if (!b) return;
        const spa_data& d = b->buffer->datas[0];
        if (d.data && d.chunk) {
            const int samples = static_cast<int>(d.chunk->size / sizeof(int16_t));
            const int16_t* src = reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(d.data) + d.chunk->offset);
            bool audible = false;
            for (int i = 0; i < samples && !audible; ++i) audible = src[i] != 0;
            if (audible) wake();
            if (!sleeping_) push(src, samples);
            lastInput_ = now();
            stalled_ = false;
        }
        pw_stream_queue_buffer(stream_, b);
    }

    void push(const int16_t* src, int samples) {
        if (samples <= 0) return;
        const int size = static_cast<int>(in_.size());
        if (count_ + samples > size) {
            std::fill(in_.begin(), in_.end(), 0.0);
            count_ = 0;
        }
        const int n = std::min(samples, size);
        for (int i = 0; i < n; ++i) in_[count_ + i] = src[i];
        count_ += n;
    }

    static uint64_t now() {
        timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    }

    void wake() {
        if (!sleeping_) return;
        sleeping_ = false;
        const long period = 1000000000L / vis_.options().framerate;
        timespec value{0, 1}, interval{period / 1000000000L, period % 1000000000L};
        pw_loop_update_timer(pw_main_loop_get_loop(loop_), timer_, &value, &interval, false);
    }

    void sleep() {
        sleeping_ = true;
        count_ = 0;
        pw_loop_update_timer(pw_main_loop_get_loop(loop_), timer_, nullptr, nullptr, false);
    }

    static void onTimer(void* data, uint64_t) { static_cast<VisualizerStream*>(data)->frame(); }

    void frame() {
        if (count_ == 0 && lastInput_ && now() - lastInput_ > kStallNs && !stalled_) {
            stalled_ = true;
            resetInput();
        }

        bool silence = true;
        for (int n = 0; n < count_ && silence; ++n) silence = in_[n] == 0.0;

        int use = count_;
        if (highFramerate_) {
            use = samplesPerFrame_ * sa::CavaCore::kChannels;
            if (count_ < use) use = count_;
            if (count_ > kBufferFrames * sa::CavaCore::kChannels + use) use = count_ - kBufferFrames * sa::CavaCore::kChannels;
        }
        const std::vector<int>& bars = vis_.execute(in_.data(), use);
        count_ -= use;
        if (count_ > 0) std::memmove(in_.data(), in_.data() + use, sizeof(double) * count_);

        if (bars != last_) {
            last_ = bars;
            sa::formatFrame(bars, vis_.options().range, line_);
            if (write(STDOUT_FILENO, line_.data(), line_.size()) != static_cast<ssize_t>(line_.size())) {
                quit(0);
                return;
            }
        }

        bool idle = silence;
        for (int v : bars) idle = idle && v == 0;
        if (idle) sleep();
    }

    static constexpr uint64_t kStallNs = 250000000ull;

    sa::VisualizerConfig cfg_;
    sa::Visualizer vis_;
    std::vector<double> in_;
    std::vector<int> last_;
    std::string line_;
    int count_ = 0;
    int samplesPerFrame_ = 0;
    bool highFramerate_ = false;
    bool sleeping_ = true;
    bool stalled_ = false;
    uint64_t lastInput_ = 0;
    int status_ = 0;

    pw_main_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_source* timer_ = nullptr;
    spa_hook coreListener_{}, streamListener_{};
    pw_core_events coreEvents_{};
    pw_stream_events streamEvents_{};
};

int startDetached(const char* self) {
    std::string reply;
    if (request("ping", reply)) return 0;

    const pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid == 0) {
        setsid();
        const std::string dir = stateDir();
        makeDirs(dir);
        const int log = open((dir + "/audio.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        const int null = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (null >= 0) dup2(null, STDIN_FILENO);
        if (log >= 0) {
            dup2(log, STDOUT_FILENO);
            dup2(log, STDERR_FILENO);
        }
        execl(self, self, "daemon", static_cast<char*>(nullptr));
        _exit(127);
    }

    for (int i = 0; i < 60; ++i) {
        usleep(50000);
        if (request("ping", reply)) return 0;
    }
    return 1;
}

}

int main(int argc, char** argv) {
    const std::string cmd = argc > 1 ? argv[1] : "";

    if (cmd == "version" || cmd == "--version") {
        std::printf("serpantinum-audio %s\n", SA_VERSION);
        return 0;
    }

    if (cmd == "daemon") return Daemon().run();

    if (cmd == "start") {
        char self[4096];
        const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
        if (n <= 0) return 1;
        self[n] = '\0';
        return startDetached(self);
    }

    if (cmd == "visualizer") {
        std::vector<std::string> args(argv + 2, argv + argc);
        for (const std::string& a : args) {
            if (a == "--help" || a == "-h") {
                std::printf("%s", sa::kVisualizerUsage);
                return 0;
            }
        }
        sa::VisualizerConfig cfg;
        std::string error;
        if (!sa::parseVisualizerArgs(args, cfg, error)) {
            std::fprintf(stderr, "serpantinum-audio: %s\n%s", error.c_str(), sa::kVisualizerUsage);
            return 64;
        }
        return VisualizerStream(cfg).run();
    }

    if (cmd == "ctl" && argc > 2) {
        std::string line;
        for (int i = 2; i < argc; ++i) line += (i > 2 ? " " : "") + std::string(argv[i]);
        std::string reply;
        if (!request(line, reply)) {
            std::fprintf(stderr, "serpantinum-audio: daemon is not running\n");
            return 2;
        }
        std::printf("%s\n", reply.c_str());
        return reply.rfind("ok", 0) == 0 || reply.rfind("set", 0) == 0 ? 0 : 1;
    }

    std::fprintf(stderr, "usage: serpantinum-audio daemon | start | ctl <command...> | visualizer [options] | version\n");
    return 64;
}
