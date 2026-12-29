#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <climits>
#if defined(ESP_PLATFORM) && !defined(LLONG_MAX)
#define LLONG_MAX __LONG_LONG_MAX__
#define LLONG_MIN (-LLONG_MAX - 1LL)
#define ULLONG_MAX (2ULL * LLONG_MAX + 1ULL)
#endif
extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "cJSON.h"
}

namespace gw {
using Time = int64_t; // monotonic microseconds
struct Key {
    uint32_t id = 0;
    uint8_t bus = 0;
    bool ext = false;
    bool operator==(const Key &o) const { return bus == o.bus && id == o.id && ext == o.ext; }
    bool valid() const { return bus < 2 && id <= (ext ? 0x1fffffffU : 0x7ffU); }
};
struct Frame {
    Key key{};
    Time at = 0;
    uint32_t command = 0, seq = 0;
    uint8_t len = 0, data[8]{};
    bool rtr = false;
    bool valid() const { return key.valid() && len <= 8; }
};
enum class Source : uint8_t { Active, Preview, Api };
struct Port {
    virtual Time now() = 0;
    // false means busy. The driver owns a copy once accepted.
    virtual bool transmit(const Frame &f, Source owner) = 0;
    virtual void log(Source owner, const char *event, const char *detail, const Frame *frame = nullptr) = 0;
    virtual bool enabled(uint8_t) = 0;
    virtual bool reserved(Key) const { return false; }
    virtual ~Port() = default;
};
constexpr int MaxPdu = 1024, MaxLinks = 8, MaxSignals = 48, MaxTimers = 32;
struct Link {
    Key rx{}, tx{};
    int ref = 0;
    uint32_t command = 0;
    bool used = false, awaiting = false, once = false, receiving = false, waitingFC = false,
         fcPending = false;
    uint8_t buf[MaxPdu]{}, sn = 0, block = 0;
    int len = 0, pos = 0;
    Time deadline = 0, next = 0, sep = 0, timeout = 1000000;
    // Optional first-response deadline after the final transmitted frame.
    Time replyWait = 0, sentAt = 0, firstAt = 0;
    bool busy() const { return len || awaiting || fcPending; }
    void clear() {
        len = pos = 0;
        receiving = waitingFC = awaiting = fcPending = false;
        deadline = replyWait = sentAt = firstAt = 0;
    }
};
struct Sink {
    virtual bool output(Frame &) = 0;
    virtual void diagnostic(Link &, const char *, int) = 0;
    virtual ~Sink() = default;
};
struct Transport {
    Link links[MaxLinks]{};
    Sink &sink;
    bool passive = false;
    explicit Transport(Sink &s) : sink(s) {}
    Link *add(Key rx, Key tx, int ref);
    bool send(Link &l, const uint8_t *data, int n, Time now, bool await);
    void receive(const Frame &f);
    void tick(Time now);
    void finish(Link &l, const char *error, int n = 0);
    void gap(int bus);
    bool owns(Key k) const;
};
struct Watch {
    Key key{};
    Frame latest{};
    bool seen = false;
};
struct Filter {
    Key key{};
    uint32_t mask = 0;
    int ref = 0;
};
struct Signal {
    Time stamp = 0, ttl = 0;
    bool set = false;
    uint8_t bus = 2;
};
struct Job {
    Frame frame{};
    uint64_t deps = 0;
    Time next = 0, period = 0;
    bool expired = false, hasFallback = false, started = false;
    Frame fallback{};
};
struct Timer {
    int ref = 0;
    Time next = 0, period = 0;
};
struct Stats {
    uint32_t queued = 0, drops = 0, replaced = 0, gaps = 0, missed = 0, expired = 0, events = 0;
};
struct Memory {
    size_t used = 0, peak = 0, cap = 384 * 1024;
};
struct Event {
    Frame frame{};
    int ref = 0;
    uint32_t gap = 0;
};
struct Reply {
    int ref = 0, len = 0;
    Key key{};
    char error[48]{};
    uint8_t data[MaxPdu]{};
};
template <class T, int N> struct Ring {
    T items[N]{};
    unsigned rd = 0, wr = 0;
    unsigned count() const { return wr - rd; }
    T *push() { return count() == N ? nullptr : &items[wr++ % N]; }
    T *pop() { return count() ? &items[rd++ % N] : nullptr; }
    void clear() { rd = wr; }
};
// Per-project EMU Black stream. Each frame owns its own freshness clock.
struct Emu {
    struct Page {
        Time at = -1;
        int32_t raw[6]{};
    };
    Page pages[8]{};
    Time ttl = 0;
    uint16_t base = 0x600;
    uint8_t bus = 2;
    bool v3 = false, dbc = false;
    void receive(const Frame &f);
    void gap(int b) {
        if (bus == b)
            for (auto &page : pages)
                page.at = -1;
    }
    static void install(lua_State *L);
};
struct Runtime : Sink {
    Emu emu{};
    struct Did {
        uint16_t id;
        int ref;
        double scale;
    } dids[16]{};
    int ndid = 0;
    bool readDid(uint16_t id, uint16_t &out);
    Port &io;
    Source source;
    std::recursive_mutex &lock;
    Transport tp;
    lua_State *L = nullptr;
    Memory mem{};
    Time limit = 0;
    int budget = 0;
    bool assembling = true, failed = false, quota = false;
    char error[224]{};
    Stats stats{};
    Watch watches[64]{};
    int nw = 0;
    Filter filters[64]{};
    int nf = 0;
    Timer timers[MaxTimers]{};
    int nt = 0;
    Job jobs[MaxTimers]{};
    int nj = 0, firstJob = 0;
    Signal signals[MaxSignals]{};
    int ns = 0;
    Ring<Event, 256> events;
    Ring<Reply, 8> replies;
    Ring<Frame, 32> outbox;
    uint32_t gapCount[2]{}, eventGap = 0;
    Time invalidThrough[2]{};
    Time arrival = 0;
    int inputBus = -1;
    Runtime(Port &p, Source s, std::recursive_mutex &m) : io(p), source(s), lock(m), tp(*this) {
        tp.passive = s == Source::Preview;
    }
    ~Runtime();
    Runtime(const Runtime &) = delete;
    bool load(const cJSON *files, bool syntaxOnly = false);
    bool call(int args, int returns = 0);
    bool run(unsigned maxCallbacks);
    bool invoke(const char *name, const char *arg, char *reply, size_t size);
    void fail(const char *message);
    void receive(const Frame &f);
    void gap(int bus);
    void tick(Time now);
    bool fresh(uint64_t deps, Time now) const;
    bool owns(Key k) const;
    int gapRef = 0;
    uint32_t gapSeen[2]{};
    bool output(Frame &frame) override;
    void diagnostic(Link &, const char *, int) override;
    void publish(const char *kind, const char *msg, const Frame *f = nullptr) {
        io.log(source, kind, msg, f);
    }
};
bool parseHex(const char *s, uint8_t *out, size_t cap, int &n);
void hex(const uint8_t *src, int len, char *dst);
bool moduleName(const char *name);
} // namespace gw
