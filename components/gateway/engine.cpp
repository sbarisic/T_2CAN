#include "gateway.hpp"
#include <cstdio>
namespace gw {
void hex(const uint8_t *src, int len, char *dst) {
    static constexpr char tab[] = "0123456789ABCDEF";
    for (int i = 0; i < len; i++) {
        *dst++ = tab[src[i] >> 4];
        *dst++ = tab[src[i] & 15];
    }
    *dst = 0;
}
static int digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}
bool parseHex(const char *s, uint8_t *out, size_t cap, int &n) {
    n = 0;
    if (!s)
        return false;
    while (*s) {
        int a = digit(*s++), b = digit(*s++);
        if (a < 0 || b < 0 || size_t(n) >= cap)
            return false;
        out[n++] = (a << 4) | b;
    }
    return true;
}
bool Runtime::output(Frame &f) {
    if (source == Source::Preview) {
        publish("would_send", "", &f);
        return true;
    }
    if (io.reserved(f.key))
        return false;
    return io.transmit(f, source);
}
void Runtime::diagnostic(Link &l, const char *err, int len) {
    if (!err && !len)
        return;
    Reply *r = replies.push();
    if (!r) {
        stats.drops++;
        return;
    }
    r->ref = l.ref;
    r->key = l.rx;
    r->len = len;
    snprintf(r->error, sizeof r->error, "%s", err ? err : "");
    if (len)
        memcpy(r->data, l.buf, len);
}
bool Runtime::owns(Key key) const {
    if (tp.owns(key))
        return true;
    for (int i = 0; i < nj; i++)
        if (jobs[i].frame.key == key)
            return true;
    return false;
}
void Runtime::gap(int bus) {
    emu.gap(bus);
    gapCount[bus]++;
    invalidThrough[bus] = io.now();
    stats.gaps++;
    for (int i = 0; i < nw; i++)
        if (watches[i].key.bus == bus)
            watches[i].seen = false;
    for (int i = 0; i < ns; i++)
        if (signals[i].bus == bus || signals[i].bus == 2)
            signals[i].set = false;
    for (int i = 0; i < nj; ++i)
        if (jobs[i].frame.key.bus == bus) {
            jobs[i].started = false;
            for (int s = 0; s < ns; ++s)
                if (jobs[i].deps & (1ULL << s))
                    signals[s].set = false;
        }
    tp.gap(bus);
    outbox.clear();
}
void Runtime::receive(const Frame &f) {
    if (failed || !f.valid() || (invalidThrough[f.key.bus] && f.at <= invalidThrough[f.key.bus]))
        return;
    if (f.key.bus == emu.bus)
        emu.receive(f);
    tp.receive(f);
    for (int i = 0; i < nw; i++) {
        auto &w = watches[i];
        if (!(f.key == w.key) || f.rtr)
            continue;
        if (w.seen)
            stats.replaced++;
        w.seen = true;
        w.latest = f;
    }
    for (int i = 0; i < nf; i++) {
        const auto &s = filters[i];
        if (s.key.bus != f.key.bus || s.key.ext != f.key.ext || ((s.key.id ^ f.key.id) & s.mask))
            continue;
        if (auto *e = events.push()) {
            *e = {f, s.ref, gapCount[f.key.bus]};
            stats.queued++;
        } else {
            stats.drops++;
            gap(f.key.bus);
            break;
        }
    }
}
bool Runtime::fresh(uint64_t deps, Time now) const {
    for (int i = 0; i < ns; i++)
        if (deps & (1ULL << i)) {
            auto &s = signals[i];
            if (!s.set || now - s.stamp >= s.ttl)
                return false;
        }
    return true;
}
void Runtime::tick(Time now) {
    if (failed || assembling)
        return;
    tp.tick(now);
    if (outbox.count()) {
        auto &f = outbox.items[outbox.rd % 32];
        if (now - f.at >= 100000) {
            stats.drops++;
            outbox.pop();
        } else if (output(f))
            outbox.pop();
    }
    int start = firstJob;
    for (int slot = 0; slot < nj; slot++) {
        int i = (start + slot) % nj;
        Job &j = jobs[i];
        if (now < j.next)
            continue;
        Time skipped = (now - j.next) / j.period;
        stats.missed += skipped;
        j.next += (skipped + 1) * j.period;
        Frame *out = &j.frame;
        if (!fresh(j.deps, now)) {
            if (!j.expired) {
                j.expired = true;
                stats.expired++;
                publish("expired", "source expired", &j.frame);
            }
            if (!j.hasFallback || !j.started)
                continue;
            out = &j.fallback;
        } else {
            j.started = true;
            j.expired = false;
        }
        if (source != Source::Preview && !io.enabled(out->key.bus))
            continue;
        out->at = now;
        // A busy mailbox can clear before this period ends. Retry only the latest payload.
        if (output(*out))
            firstJob = (i + 1) % nj;
        else
            j.next -= j.period;
    }
}
} // namespace gw
