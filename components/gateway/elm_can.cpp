#include "elm.hpp"
#include <algorithm>
namespace gw {
void Elm::Settings::select(int value, int busRate) {
    active = false;
    protocol = value & 15;
    automatic = !protocol || (value & 16);
    if (protocol < 6 || protocol > 9)
        protocol = busRate == 250000 ? 8 : 6;
    tx = functionalId();
    customHeader = false;
    filter = mask = learned = 0;
    receiver = -1;
}
int Elm::Settings::directedEcu() const {
    int ecu = extended() ? (tx >> 8) & 255 : tx - 0x7e0;
    if (ecu < 0 || (!extended() && ecu > 7))
        return -1;
    return tx == directedId(ecu) ? ecu : -1;
}
bool Elm::Settings::accepts(int id) const {
    return !((id ^ filter) & mask) && (transmitter < 0 || (id & 255) == transmitter) &&
           (receiver < 0 || ((id >> 8) & 255) == (receiver & (extended() ? 255 : 7)));
}
bool Elm::Settings::flowFrame(Frame &f, int ecu, bool first) const {
    if (!flow || (!first && fcMode < 8))
        return false;
    int base = fcMode & 7;
    int id = base == 1 ? fcHeader : directedId(ecu);
    // Wireless diagnostics may only use OBD request IDs and ISO-TP flow
    // control PDUs. A configurable FC must never become a raw write path.
    if (extended() ? ((id & 0xffff00ff) != (unsigned)directedId(0)) : id < 0x7e0 || id > 0x7e7)
        return false;
    if (base && (!fcLen || fcData[0] < 0x30 || fcData[0] > 0x32))
        return false;
    f.key.id = id;
    f.key.ext = extended();
    memset(f.data, 0, sizeof f.data);
    int k = prefix();
    if (k)
        f.data[0] = address;
    if (base)
        memcpy(f.data + k, fcData, fcLen);
    else
        f.data[k] = 0x30;
    f.len = variable ? k + std::max(3, base ? fcLen : 3) : 8;
    return true;
}
bool ElmExchange::owns(Key key) const {
    if (!active || key.bus != bus || key.ext != c.extended())
        return false;
    if (int(key.id) == c.tx || ((c.fcMode & 7) == 1 && int(key.id) == c.fcHeader))
        return true;
    int ecu = c.extended() ? int(key.id & 255) : int(key.id & 7);
    if (int(key.id) == c.replyId(ecu) && (c.tx == c.functionalId() || ecu == c.directedEcu()))
        return true;
    if (c.extended())
        ecu = (key.id >> 8) & 255;
    return c.tx == c.functionalId() && int(key.id) == c.directedId(ecu);
}
bool ElmExchange::begin(const Elm &elm, uint8_t channel, const uint8_t *q, int n, uint32_t cmd, Time now,
                        Port &port) {
    if (active || !q || n < 1 || n > 8 || !port.enabled(channel))
        return false;
    c = elm.settings;
    const int k = c.prefix();
    const bool segmented = n > 7 - k;
    if ((n == 8 && !c.allowLong) || (c.directedEcu() < 0 && (c.tx != c.functionalId() || segmented)))
        return false;
    bus = channel;
    length = n;
    command = cmd;
    memcpy(request, q, n);
    count = 0;
    limit = elm.wanted;
    failed = sendTail = false;
    Frame f{{uint32_t(c.tx), bus, c.extended()}, now, cmd};
    if (k)
        f.data[0] = c.address;
    if (segmented) {
        f.data[k] = 0x10;
        f.data[k + 1] = n;
        memcpy(f.data + k + 2, q, 6 - k);
        f.len = 8;
    } else {
        f.data[k] = n;
        memcpy(f.data + k + 1, q, n);
        f.len = c.variable ? n + k + 1 : 8;
    }
    if (!port.transmit(f, Source::Api))
        return false;
    active = true;
    sent = !segmented;
    waitingFC = segmented;
    sentAt = now;
    deadline = now + (segmented ? 1000000 : Time(c.waitMs()) * 1000);
    hardStop = now + Time(c.waitMs()) * 1000 + 3000000;
    return true;
}
void ElmExchange::receive(const Frame &f) {
    if (!active || failed || !f.valid() || f.rtr || f.at < sentAt || f.key.bus != bus ||
        f.key.ext != c.extended())
        return;
    const int ecu = c.extended() ? int(f.key.id & 255) : int(f.key.id) - 0x7e8;
    if (ecu < 0 || (!c.extended() && ecu > 7) || int(f.key.id) != c.replyId(ecu) ||
        (c.tx != c.functionalId() && ecu != c.directedEcu()) || !c.accepts(f.key.id))
        return;
    const int k = c.prefix();
    if (f.len <= k || (k && f.data[0] != c.addressIn()))
        return;
    const auto *d = f.data + k;
    const int bytes = f.len - k, pci = d[0] >> 4, arg = d[0] & 15;
    if (waitingFC) {
        if (pci != 3 || f.at > deadline)
            return;
        if (bytes < 3 || arg > 1) {
            failed = true;
            return;
        }
        if (arg == 0) {
            waitingFC = false;
            sendTail = true;
        }
        return;
    }
    if (!sent || !c.replies)
        return;
    Answer *a = nullptr;
    for (int i = 0; i < count; i++)
        if (answers[i].ecu == ecu)
            a = answers + i;
    int used = 0;
    if (pci == 0 || pci == 1) {
        if (a || count == MaxLinks || f.at > deadline)
            return;
        int offset = pci ? 2 : 1;
        if (bytes <= offset)
            return;
        int total = pci ? (arg << 8) | d[1] : arg;
        if (!total || (pci && (f.len != 8 || total <= 7 - k || total > MaxPdu)) || (!pci && total >= bytes))
            return;
        const auto *p = d + offset;
        if (p[0] != request[0] + 0x40 && !(p[0] == 0x7f && total >= 3 && p[1] == request[0]))
            return;
        if (p[0] != 0x7f && length >= 2 && (request[0] == 1 || request[0] == 2 || request[0] == 9) &&
            (total < 2 || p[1] != request[1]))
            return;
        a = answers + count++;
        a->ecu = ecu;
        a->total = total;
        a->first = f.at;
        a->sn = 1;
        a->block = 0;
        a->parts = 0;
        a->pending = a->failed = a->done = false;
        a->used = pci ? bytes - offset : total;
        memcpy(a->bytes, p, a->used);
        used = k + offset + a->used;
    } else if (pci == 2 && a && !a->done && !a->failed) {
        if (arg != a->sn || bytes < 2 || f.at > a->expires || (a->pending && c.fcMode < 8)) {
            a->failed = true;
            return;
        }
        int take = std::min(bytes - 1, a->total - a->used);
        if (take < a->total - a->used && f.len != 8) {
            a->failed = true;
            return;
        }
        memcpy(a->bytes + a->used, d + 1, take);
        a->used += take;
        a->sn = (a->sn + 1) & 15;
        used = k + 1 + take;
    } else
        return;
    if (a->parts >= int(sizeof a->frames / sizeof a->frames[0])) {
        a->failed = true;
        return;
    }
    auto &part = a->frames[a->parts++];
    part.dlc = f.len;
    part.used = used;
    memcpy(part.data, f.data, f.len);
    a->done = a->used == a->total;
    // With flow control disabled a tester may inspect the original first frame.
    if (!c.flow && pci == 1 && (!c.caf || c.headers))
        a->done = true;
    a->expires = f.at + 1000000;
    bool need = pci == 1 || (pci == 2 && !a->done && a->block > 0 && !--a->block);
    if (c.flow && (need || c.fcMode >= 8)) {
        if (a->pending || !c.flowFrame(a->fc, ecu, need)) {
            a->failed = true;
            return;
        }
        a->fc.key.bus = bus;
        a->pending = true;
        a->block = a->fc.data[k + 1];
    }
}
void ElmExchange::tick(Time now, Port &port) {
    if (!active)
        return;
    if (failed || !port.enabled(bus) || now >= hardStop) {
        active = false;
        return;
    }
    if (waitingFC || sendTail) {
        if (now >= deadline) {
            active = false;
            return;
        }
        if (sendTail) {
            Frame f{{uint32_t(c.tx), bus, c.extended()}, now, command};
            int k = c.prefix();
            if (k)
                f.data[0] = c.address;
            f.data[k] = 0x21;
            int take = length - (6 - k);
            memcpy(f.data + k + 1, request + 6 - k, take);
            f.len = c.variable ? take + 1 + k : 8;
            if (port.transmit(f, Source::Api)) {
                sentAt = now;
                sent = true;
                sendTail = false;
                deadline = now + Time(c.waitMs()) * 1000;
            }
        }
        return;
    }
    if (!c.replies) {
        active = false;
        return;
    }
    bool pending = false;
    int complete = 0;
    for (int i = 0; i < count; i++) {
        auto &a = answers[i];
        if (a.failed)
            continue;
        if (a.pending) {
            a.fc.at = now;
            a.fc.command = command;
            if (port.transmit(a.fc, Source::Api))
                a.pending = false;
        }
        if (a.pending || !a.done) {
            if (now < a.expires)
                pending = true;
            else
                a.failed = true;
        } else
            ++complete;
    }
    if (!pending && (now >= deadline || (limit && complete >= limit) || (c.directedEcu() >= 0 && complete)))
        active = false;
}
void ElmExchange::finish(Elm &elm) {
    Time slowest = -1;
    if (failed) {
        elm.canError = true;
        return;
    }
    if (!c.replies)
        return;
    for (int i = 0; i < count; ++i) {
        auto &a = answers[i];
        if (a.failed || !a.done || a.pending || (limit && elm.responses >= limit))
            continue;
        slowest = std::max(slowest, a.first - sentAt);
        if (c.caf && !c.headers)
            elm.response(c.replyId(a.ecu), a.bytes, a.total);
        else {
            ++elm.responses;
            for (int j = 0; j < a.parts; j++) {
                auto &part = a.frames[j];
                Frame f{{uint32_t(c.replyId(a.ecu)), bus, c.extended()}};
                f.len = part.dlc;
                memcpy(f.data, part.data, f.len);
                elm.record(f);
                elm.printFrame(f, c.caf ? part.used : f.len);
            }
        }
    }
    elm.settings.observe(slowest);
}
} // namespace gw
