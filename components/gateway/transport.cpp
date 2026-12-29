#include "gateway.hpp"
#include <algorithm>
namespace gw {
bool Transport::owns(Key k) const {
    for (auto &l : links)
        if (l.used && (k == l.rx || k == l.tx))
            return true;
    return false;
}
Link *Transport::add(Key rx, Key tx, int ref) {
    if (!rx.valid() || !tx.valid() || rx.bus != tx.bus || rx == tx || owns(rx) || owns(tx))
        return nullptr;
    for (auto &l : links)
        if (!l.used) {
            l = {};
            l.rx = rx;
            l.tx = tx;
            l.used = true;
            l.ref = ref;
            return &l;
        }
    return nullptr;
}
void Transport::finish(Link &l, const char *err, int n) {
    sink.diagnostic(l, err, n);
    l.clear();
    if (l.once)
        l.used = false;
}
void Transport::gap(int bus) {
    for (auto &l : links)
        if (l.used && l.rx.bus == bus && l.busy())
            finish(l, "input gap");
}
bool Transport::send(Link &l, const uint8_t *data, int n, Time now, bool await) {
    if (!l.used || l.busy() || n < 1 || n > MaxPdu)
        return false;
    l.awaiting = await;
    l.deadline = now + l.timeout;
    memcpy(l.buf, data, n);
    l.len = n;
    l.pos = 0;
    l.sn = 1;
    l.next = now;
    l.block = 0;
    l.sep = 0;
    return true;
}
void Transport::receive(const Frame &f) {
    if (!f.valid() || f.rtr || !f.len)
        return;
    for (auto &l : links) {
        if (!l.used || !(l.rx == f.key))
            continue;
        const auto *d = f.data;
        const int pci = d[0] >> 4;
        const int arg = d[0] & 15;
        if (l.waitingFC) {
            if (pci != 3)
                return;
            if (f.len < 3 || arg > 1) {
                finish(l, "flow control rejected");
                return;
            }
            if (arg == 1)
                return; // WAIT is bounded by the original deadline.
            l.block = d[1];
            l.sep = d[2] <= 127 ? d[2] * 1000 : (d[2] >= 0xf1 && d[2] <= 0xf9 ? (d[2] - 0xf0) * 100 : 127000);
            l.waitingFC = false;
            l.next = f.at;
            l.deadline = f.at + l.timeout;
            return;
        }
        if (l.len && !l.receiving)
            return;
        if (l.receiving && pci != 2) {
            finish(l, "interrupted transfer");
            return;
        }
        if (pci == 0) {
            if (!arg || arg >= f.len) {
                finish(l, "invalid single frame");
                return;
            }
            l.firstAt = f.at;
            memcpy(l.buf, d + 1, arg);
            finish(l, nullptr, arg);
            return;
        }
        if (pci == 1) {
            if (f.len != 8) {
                finish(l, "short first frame");
                return;
            }
            int n = (arg << 8) | d[1];
            if (n < 8 || n > MaxPdu) {
                finish(l, "unsupported PDU length");
                return;
            }
            l.firstAt = f.at;
            l.receiving = true;
            l.len = n;
            l.sn = 1;
            l.pos = 6;
            memcpy(l.buf, d + 2, 6);
            l.fcPending = !passive;
            l.deadline = f.at + l.timeout;
            return;
        }
        if (pci == 2 && l.receiving) {
            int take = std::min(7, l.len - l.pos);
            if (arg != l.sn || f.len < take + 1 || l.fcPending) {
                finish(l, "sequence gap");
                return;
            }
            memcpy(l.buf + l.pos, d + 1, take);
            l.pos += take;
            l.sn = (l.sn + 1) & 15;
            l.deadline = f.at + l.timeout;
            if (l.pos == l.len)
                finish(l, nullptr, l.len);
        }
        return;
    }
}
void Transport::tick(Time now) {
    for (auto &l : links) {
        if (!l.used || !l.busy())
            continue;
        if (now >= l.deadline) {
            finish(l, "transport timeout");
            continue;
        }
        Frame f{};
        f.key = l.tx;
        f.len = 8;
        f.at = now;
        f.command = l.command;
        if (l.fcPending) {
            f.data[0] = 0x30;
            f.data[2] = 2;
            if (sink.output(f))
                l.fcPending = false;
            continue;
        }
        if (l.receiving || l.waitingFC || !l.len || now < l.next)
            continue;
        if (!l.pos && l.len > 7) {
            f.data[0] = 0x10 | (l.len >> 8);
            f.data[1] = l.len & 255;
            memcpy(f.data + 2, l.buf, 6);
            if (sink.output(f)) {
                l.pos = 6;
                l.waitingFC = true;
                l.deadline = now + l.timeout;
            }
            continue;
        }
        int take = std::min(7, l.len - l.pos);
        f.data[0] = l.pos ? 0x20 | l.sn : take;
        memcpy(f.data + 1, l.buf + l.pos, take);
        if (!sink.output(f))
            continue;
        l.pos += take;
        l.sn = (l.sn + 1) & 15;
        l.next = now + l.sep;
        l.deadline = now + l.timeout;
        if (l.pos == l.len) {
            l.len = l.pos = 0;
            l.sentAt = now;
            if (!l.awaiting)
                finish(l, nullptr, 0);
            else if (l.replyWait)
                l.deadline = now + l.replyWait;
        } else if (l.block && !--l.block)
            l.waitingFC = true;
    }
}
} // namespace gw
