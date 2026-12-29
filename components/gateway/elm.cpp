#include "elm.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
namespace gw {
namespace {
int hexNumber(const char *s, int digits) {
    if (int(strlen(s)) != digits)
        return -1;
    unsigned v = 0;
    for (int i = 0; i < digits; i++) {
        char c = s[i];
        if (!isxdigit((unsigned char)c))
            return -1;
        v = v * 16 + (c <= '9' ? c - '0' : c - 'A' + 10);
    }
    return digits == 8 ? v & 0x1fffffff : v;
}
bool fresh(const Emu &e, int page, Time now) {
    auto t = e.pages[page].at;
    return t >= 0 && now >= t && now - t < e.ttl;
}
int word(uint8_t *dst, int value) {
    if (value < 0 || value > 65535)
        return 0;
    dst[0] = value >> 8;
    dst[1] = value & 255;
    return 2;
}
int byte(uint8_t *dst, int value) {
    if (value < 0 || value > 255)
        return 0;
    dst[0] = value;
    return 1;
}
constexpr uint8_t pids[] = {5, 0xb, 0xc, 0xd, 0xe, 0xf, 0x11, 0x20, 0x33, 0x40, 0x42, 0x44, 0x49, 0x52, 0x5c};
int sensor(const Emu &e, Time now, int pid, uint8_t *dst) {
    if (pid == 0 || pid == 0x20 || pid == 0x40) {
        uint32_t mask = 0;
        for (int p : pids)
            if (p > pid && p <= pid + 32 && (p != 0x49 || e.v3))
                mask |= 1u << (32 - (p - pid));
        for (int j = 0; j < 4; j++)
            dst[j] = uint8_t(mask >> (24 - 8 * j));
        return 4;
    }
    const auto *p = e.pages;
    switch (pid) {
    case 5:
        return fresh(e, 2, now) ? byte(dst, p[2].raw[5] + 40) : 0;
    case 0xb:
        return fresh(e, 0, now) ? byte(dst, p[0].raw[3]) : 0;
    case 0xc:
        return fresh(e, 0, now) ? word(dst, p[0].raw[0] * 4) : 0;
    case 0xd:
        return fresh(e, 2, now) ? byte(dst, p[2].raw[0]) : 0;
    case 0xe:
        return fresh(e, 3, now) ? byte(dst, p[3].raw[0] + 128) : 0;
    case 0xf:
        return fresh(e, 0, now) ? byte(dst, p[0].raw[2] + 40) : 0;
    case 0x11: {
        int page = e.v3 ? 5 : 0;
        return fresh(e, page, now) ? byte(dst, (p[page].raw[e.v3 ? 0 : 1] * 255 + 100) / 200) : 0;
    }
    case 0x33:
        return fresh(e, 2, now) ? byte(dst, p[2].raw[1]) : 0;
    case 0x42:
        return fresh(e, 4, now) ? word(dst, p[4].raw[2] * 27) : 0;
    case 0x44: {
        int div = e.dbc ? 128 : 100;
        return fresh(e, 7, now) ? word(dst, (p[7].raw[3] * 32768 + div / 2) / div) : 0;
    }
    case 0x49:
        return e.v3 && fresh(e, 0, now) ? byte(dst, (p[0].raw[1] * 255 + 100) / 200) : 0;
    case 0x52:
        return fresh(e, 4, now) ? byte(dst, (p[4].raw[5] * 255 + 50) / 100) : 0;
    case 0x5c:
        return fresh(e, 2, now) ? byte(dst, p[2].raw[2] + 40) : 0;
    default:
        return 0;
    }
}
int extended(const Emu &e, Time now, int did, uint8_t *dst) {
    // All custom DIDs use two big-endian bytes. See examples/car-scanner.
    struct Mapping {
        int page, slot, mul, div;
    };
    static constexpr Mapping fields[] = {{2, 3, 100, 16},  {2, 2, 1, 1}, {2, 4, 100, 16},   {7, 0, 1, 1},
                                         {0, 4, 1000, 62}, {4, 0, 1, 1}, {7, 3, 1000, 100}, {4, 5, 1, 1},
                                         {3, 4, 1, 1},     {3, 5, 1, 1}, {4, 3, 1, 1},      {0, 1, 5, 1},
                                         {4, 1, 1, 1},     {4, 4, 1, 1}, {3, 2, 1000, 128}, {0, 3, 1, 1}};
    if (did < 0x1001 || did > 0x1010 || (did == 0x100c && !e.v3))
        return 0;
    auto f = fields[did - 0x1001];
    if (!fresh(e, f.page, now))
        return 0;
    int v = e.pages[f.page].raw[f.slot];
    if (did == 0x1007 && e.dbc)
        f.div = 128;
    if (did == 0x100b)
        v = (v >> 7) & 1;
    if (did == 0x100d)
        v += 40;
    if (did == 0x100e)
        v = (v >> 5) & 1;
    return word(dst, (v * f.mul + f.div / 2) / f.div);
}
} // namespace
// Observe the slowest first reply, excluding ISO-TP reassembly and radio latency.
// Raise the estimate immediately, decay slowly, and retry at the ST ceiling after a miss.
void Elm::Settings::observe(Time elapsedUs) {
    if (!adaptive || elapsedUs < 0) {
        learned = 0;
        return;
    }
    const int ms = int((std::min<Time>(elapsedUs, 2000000) + 999) / 1000);
    const int target = std::min(timeout * multiplier,
                                adaptive == 1 ? std::max(40, ms * 2 + 20) : std::max(16, ms + ms / 2 + 8));
    if (learned <= target)
        learned = target;
    else
        learned -= (learned - target + (adaptive == 1 ? 3 : 1)) / (adaptive == 1 ? 4 : 2);
}
bool Elm::feed(char c) {
    if (c == '\r')
        return true;
    if (c == '\n')
        return false;
    if (c < ' ' || c > '~' || used >= sizeof(input) - 1)
        bad = true;
    else
        input[used++] = c;
    return false;
}
void Elm::put(const char *s) {
    size_t n = strlen(s);
    const size_t limit = settings.allowLong ? sizeof output : 4096;
    if (size >= limit || n >= limit - size) {
        full = true;
        return;
    }
    memcpy(output + size, s, n + 1);
    size += n;
}
void Elm::line(const char *s) {
    put(s);
    put(settings.lf ? "\r\n" : "\r");
}
void Elm::execute(ElmSource &src, const Emu &cache, Time now, ElmMode mode) {
    size = 0;
    output[0] = 0;
    full = canError = false;
    responses = wanted = 0;
    input[used] = 0;
    if (settings.activity && settings.inactivity &&
        now - settings.activity >= Time(settings.inactivity) * 655360)
        settings.active = false;
    if (settings.echo)
        line(input);
    char cmd[sizeof input]{};
    int j = 0;
    for (unsigned i = 0; i < used; i++)
        if (input[i] != ' ')
            cmd[j++] = char(toupper((unsigned char)input[i]));
    if (bad) {
        cmd[0] = 0;
        last[0] = 0;
    } else if (j)
        strcpy(last, cmd);
    else
        strcpy(cmd, last);
    bad = false;
    used = 0;
    if (!*cmd)
        line("?");
    else if (!strncmp(cmd, "AT", 2))
        at(cmd + 2, cache, now, src);
    else {
        settings.activity = now;
        obd(cmd, src, cache, now, mode);
        if (responses)
            settings.active = true;
        if (canError)
            settings.active = false;
    }
    if (monitoring)
        return;
    line("");
    put(">");
    if (full) {
        size = 0;
        line("BUFFER FULL");
        line("");
        put(">");
    }
}
void Elm::reset(ElmSource &src) {
    settings = {};
    settings.select(src.recall(), src.rate());
    settings.silent = src.silent();
    monitoring = bad = full = skipLf = canError = false;
    used = size = 0;
    input[0] = output[0] = last[0] = 0;
}
void Elm::at(const char *s, const Emu &cache, Time now, ElmSource &src) {
    auto is = [&](const char *name) { return !strcmp(s, name); };
    auto &c = settings;
    auto param = [&](const char *prefix, int n) {
        size_t k = strlen(prefix);
        return strncmp(s, prefix, k) ? -1 : hexNumber(s + k, n);
    };
    auto id = [&](const char *prefix) {
        int v = param(prefix, 3);
        if (v >= 0)
            return v & 0x7ff;
        return param(prefix, 8);
    };
    int v;
    const int oldTx = c.tx;
    if (is("Z") || is("WS") || is("I")) {
        if (!is("I")) {
            c = {};
            c.select(src.recall(), src.rate());
            c.silent = src.silent();
        }
        return line("ELM327 v1.5");
    }
    if (is("@1"))
        return line("T2CAN OBDII");
    if (is("DP") || is("DPN")) {
        char buf[64];
        if (is("DP"))
            snprintf(buf, sizeof buf, "%sISO 15765-4 (CAN %d/%d)", c.automatic ? "AUTO, " : "",
                     c.extended() ? 29 : 11, c.rate() / 1000);
        else
            snprintf(buf, sizeof buf, "%s%d", c.automatic ? "A" : "", c.protocol);
        return line(buf);
    }
    if (is("IA"))
        return line(c.active ? "Y" : "N");
    if (is("AMC")) {
        number(int(std::min<Time>(255, std::max<Time>(0, now - c.activity) / 655360)), 2);
        return line("");
    }
    if ((v = param("AMT", 2)) >= 0) {
        c.inactivity = v;
        return line("OK");
    }
    if (is("BD")) {
        number(c.dumpSize, 2);
        for (auto byte : c.dump) {
            if (c.spaces)
                put(" ");
            number(byte, 2);
        }
        return line("");
    }
    if (is("CS")) {
        int tx, rx;
        if (!src.counters(tx, rx))
            return line("CAN ERROR");
        put("T:");
        if (tx > 255)
            put("OFF");
        else
            number(tx, 2);
        put(" R:");
        number(rx, 2);
        line("");
        return;
    }
    if (is("RV")) {
        if (!fresh(cache, 4, now))
            return line("NO DATA");
        int tenths = (cache.pages[4].raw[2] * 27 + 50) / 100;
        char buf[24];
        snprintf(buf, sizeof buf, "%d.%dV", tenths / 10, tenths % 10);
        return line(buf);
    }
    if (is("D")) {
        c = {};
        c.select(src.recall(), src.rate());
        c.silent = src.silent();
    } else if (is("E0") || is("E1"))
        c.echo = s[1] == '1';
    else if (is("L0") || is("L1"))
        c.lf = s[1] == '1';
    else if (is("S0") || is("S1"))
        c.spaces = s[1] == '1';
    else if (is("H0") || is("H1"))
        c.headers = s[1] == '1';
    else if (is("R0") || is("R1"))
        c.replies = s[1] == '1';
    else if (is("C0") || is("C1"))
        c.confirm = s[1] == '1';
    else if (is("D0") || is("D1"))
        c.dlc = s[1] == '1';
    else if (is("V0") || is("V1"))
        c.variable = s[1] == '1';
    else if (is("M0") || is("M1"))
        c.memory = s[1] == '1';
    else if (is("CAF0") || is("CAF1"))
        c.caf = s[3] == '1';
    else if (is("CSM0") || is("CSM1"))
        c.silent = s[3] == '1';
    else if (is("CFC0") || is("CFC1"))
        c.flow = s[3] == '1';
    else if (is("AL") || is("NL"))
        c.allowLong = is("AL");
    else if (is("AT0") || is("AT1") || is("AT2")) {
        c.adaptive = s[2] - '0';
        c.learned = 0;
    } else if (is("CTM1") || is("CTM5")) {
        c.multiplier = s[3] - '0';
        c.learned = 0;
    } else if ((v = param("ST", 2)) >= 0) {
        c.timeout = v ? v * 4 : 200;
        c.learned = 0;
    } else if (is("SP00")) {
        src.remember(0);
        c.select(0, src.rate());
    } else if (!strncmp(s, "SP", 2) || !strncmp(s, "TP", 2)) {
        const char *p = s + 2;
        bool automatic = strlen(p) == 2 && (p[0] == 'A' || p[1] == 'A');
        if (!automatic && strlen(p) != 1)
            return line("?");
        int proto = p[automatic && p[0] == 'A'] - '0';
        if (proto != 0 && (proto < 6 || proto > 9))
            return line("?");
        int saved = proto && automatic ? proto + 16 : proto;
        c.select(saved, src.rate());
        if (s[0] == 'S' && proto)
            src.remember(saved);
    } else if ((v = param("SH", 6)) >= 0 || (v = id("SH")) >= 0) {
        if (strlen(s) == 10)
            c.priority = v >> 24;
        c.tx = c.extended() ? (c.priority << 24) | (v & 0xffffff) : v & 0x7ff;
        c.customHeader = true;
    } else if ((v = param("CP", 2)) >= 0) {
        c.priority = v & 31;
        if (c.extended())
            c.tx = (c.priority << 24) | (c.tx & 0xffffff);
    } else if ((v = param("TA", 2)) >= 0) {
        c.tester = v;
        if (!c.customHeader)
            c.tx = c.functionalId();
    } else if (is("CEA")) {
        c.address = c.receiveAddress = -1;
    } else if ((v = param("CEA", 2)) >= 0)
        c.address = v;
    else if ((v = param("CER", 2)) >= 0)
        c.receiveAddress = v;
    else if ((v = param("SR", 2)) >= 0 || (v = param("RA", 2)) >= 0)
        c.receiver = v;
    else if ((v = param("FT", 2)) >= 0)
        c.transmitter = v;
    else if (is("FT"))
        c.transmitter = -1;
    else if (is("CRA") || is("AR")) {
        c.filter = c.mask = 0;
        c.receiver = -1;
        c.learned = 0;
    } else if (!strncmp(s, "CRA", 3)) {
        const char *p = s + 3;
        size_t n = strlen(p);
        if (n != 3 && n != 8)
            return line("?");
        unsigned value = 0, mask = 0;
        for (; *p; ++p) {
            value <<= 4;
            mask <<= 4;
            if (*p == 'X')
                continue;
            if (!isxdigit((unsigned char)*p))
                return line("?");
            value |= *p <= '9' ? *p - '0' : *p - 'A' + 10;
            mask |= 15;
        }
        unsigned bits = n == 3 ? 0x7ff : 0x1fffffff;
        c.mask = mask & bits;
        c.filter = value & bits;
        c.learned = 0;
    } else if ((v = id("CF")) >= 0) {
        c.filter = v;
        c.learned = 0;
    } else if ((v = id("CM")) >= 0) {
        c.mask = v;
        c.learned = 0;
    } else if ((v = id("FCSH")) >= 0)
        c.fcHeader = v;
    else if (!strncmp(s, "FCSD", 4)) {
        uint8_t bytes[5];
        int n;
        if (!s[4] || !parseHex(s + 4, bytes, 5, n))
            return line("?");
        memcpy(c.fcData, bytes, n);
        c.fcLen = n;
    } else if ((v = param("FCSM", 1)) >= 0) {
        int base = v & 7;
        if (base > 2 || (base && !c.fcLen) || (base == 1 && c.fcHeader < 0))
            return line("?");
        c.fcMode = v;
    } else if (is("MA") || param("MR", 2) >= 0 || param("MT", 2) >= 0) {
        // Never retime or change ACK behaviour of a controller shared with Lua.
        if (src.rate() != c.rate() || (c.silent && !src.silent()))
            return line("CAN ERROR");
        c.active = false;
        monitoring = true;
        skipLf = true;
        monitorRx = param("MR", 2);
        monitorTx = param("MT", 2);
        return;
    } else if (is("PC")) {
        c.active = false;
        c.tx = c.functionalId();
        c.customHeader = false;
        c.mask = c.filter = c.learned = 0;
        c.receiver = -1;
    } else if (!is("") && !is("FE"))
        return line("?");
    if (oldTx != c.tx)
        c.learned = 0;
    line("OK");
}
void Elm::number(int n, int digits) {
    char text[12];
    snprintf(text, sizeof text, "%0*X", digits, unsigned(n));
    put(text);
}
void Elm::header(int id, int dlc) {
    if (!settings.headers)
        return;
    if (settings.extended()) {
        for (int i = 3; i >= 0; --i) {
            number((id >> (8 * i)) & 255, 2);
            if (settings.spaces)
                put(" ");
        }
    } else {
        number(id, 3);
        if (settings.spaces)
            put(" ");
    }
    if (settings.dlc) {
        number(dlc, 1);
        if (settings.spaces)
            put(" ");
    }
}
void Elm::record(const Frame &f) {
    auto &c = settings;
    c.dumpSize = 0;
    for (int i = f.key.ext ? 3 : 1; i >= 0; --i)
        c.dump[c.dumpSize++] = uint8_t(f.key.id >> (i * 8));
    if (!f.rtr)
        for (int i = 0; i < f.len; ++i)
            c.dump[c.dumpSize++] = f.data[i];
}
void Elm::printFrame(const Frame &f, int count) {
    header(f.key.id, f.len);
    if (f.rtr)
        return line("RTR");
    for (int j = 0; j < count; ++j) {
        if (j && settings.spaces)
            put(" ");
        number(f.data[j], 2);
    }
    line("");
}
void Elm::monitorFrame(const Frame &f) {
    auto &c = settings;
    int id = f.key.id;
    if (!monitoring || !f.valid() || f.key.ext != c.extended() || !c.accepts(id) ||
        (monitorRx >= 0 && ((id >> 8) & 255) != (monitorRx & (c.extended() ? 255 : 7))) ||
        (monitorTx >= 0 && (id & 255) != monitorTx) ||
        (c.prefix() && (!f.len || f.rtr || f.data[0] != c.addressIn())))
        return;
    if (f.rtr && !c.headers && c.caf)
        return;
    record(f);
    printFrame(f, f.len);
}
void Elm::stopMonitor(bool overflow) {
    monitoring = false;
    skipLf = false;
    size = 0;
    full = false;
    line(overflow ? "BUFFER FULL" : "STOPPED");
    line("");
    put(">");
}
void Elm::response(int id, const uint8_t *bytes, int n) {
    auto &c = settings;
    if (!c.replies || !c.accepts(id) || !bytes || n <= 0 || n > MaxPdu || (wanted && responses >= wanted))
        return;
    ++responses;
    bool simple = c.caf && !c.headers, multi = n > 7 - c.prefix();
    if (multi && simple) {
        number(n, 3);
        line("");
    }
    int offset = 0, seq = 0;
    while (offset < n) {
        Frame frame{{uint32_t(id), 0, c.extended()}};
        auto &d = frame.data;
        int k = 0;
        if (c.prefix())
            d[k++] = c.addressIn();
        if (multi && !offset) {
            d[k++] = 0x10 | (n >> 8);
            d[k++] = n;
        } else
            d[k++] = multi ? 0x20 | (seq & 15) : n;
        int take = std::min(n - offset, 8 - k);
        memcpy(d + k, bytes + offset, take);
        frame.len = c.variable ? k + take : 8;
        record(frame);
        if (simple) {
            if (multi) {
                number(seq & 15, 1);
                put(c.spaces ? ": " : ":");
            }
            for (int i = 0; i < take; i++) {
                if (i && c.spaces)
                    put(" ");
                number(bytes[offset + i], 2);
            }
            line("");
        } else
            printFrame(frame, c.caf ? k + take : frame.len);
        offset += take;
        ++seq;
    }
}
void Elm::obd(char *cmd, ElmSource &src, const Emu &cache, Time now, ElmMode mode) {
    int len = strlen(cmd), n = 0;
    if (len % 2) {
        wanted = hexNumber(cmd + len - 1, 1);
        if (wanted < 1)
            return line("?");
        cmd[len - 1] = 0;
    }
    uint8_t request[8]{}, reply[40]{};
    if (!parseHex(cmd, request, sizeof request, n) || n == 0)
        return line("?");
    const uint8_t *q = request;
    auto &c = settings;
    if (!settings.caf) {
        if (n < 2 || !q[0] || q[0] >= n)
            return line("?");
        n = q[0];
        ++q;
    }
    if (n > (settings.allowLong ? 8 : 7))
        return line("?");
    bool current = q[0] == 1 && n >= 2;
    bool custom = q[0] == 0x22 && n == 3;
    bool local = mode == ElmMode::Virtual || (mode == ElmMode::Hybrid && (current || custom));
    if (local && !c.replies)
        return;
    const int virtualEcu = c.extended() ? 0x10 : 0;
    if (local && (c.tx == c.functionalId() || c.tx == c.directedId(virtualEcu))) {
        if (current) {
            reply[0] = 0x41;
            int pos = 1;
            for (int i = 1; i < n; i++) {
                int k = sensor(cache, now, q[i], reply + pos + 1);
                if (k) {
                    reply[pos] = q[i];
                    pos += 1 + k;
                }
            }
            if (pos > 1)
                response(c.replyId(virtualEcu), reply, pos);
        } else if (custom) {
            int did = (q[1] << 8) | q[2];
            reply[0] = 0x62;
            reply[1] = q[1];
            reply[2] = q[2];
            int k = extended(cache, now, did, reply + 3);
            uint16_t value;
            if (did >= 0x2000 && did <= 0x2fff && src.custom(did, value))
                k = word(reply + 3, value);
            if (k)
                response(c.replyId(virtualEcu), reply, k + 3);
        }
    } else if (!local && (n <= 7 - c.prefix() || c.tx != c.functionalId()) &&
               (c.tx == c.functionalId() || c.directedEcu() >= 0) &&
               (current || (n == 1 && (q[0] == 3 || q[0] == 7 || q[0] == 0xa)) || (n == 2 && q[0] == 9) ||
                (n == 3 && q[0] == 2))) {
        if (c.rate() != src.rate() && c.automatic && !c.customHeader)
            c.select(16 + (src.rate() == 250000 ? 8 : 6) + (c.extended() ? 1 : 0), src.rate());
        if (c.rate() != src.rate())
            return line("CAN ERROR");
        src.query(*this, q, n);
        if (c.automatic && !responses && !canError && c.replies && !c.customHeader && current && n == 2 &&
            !q[1] && !c.mask && !c.prefix()) {
            const auto prior = c;
            c.select(16 + (c.protocol ^ 1), src.rate());
            src.query(*this, q, n);
            if (!responses)
                c = prior;
        }
    }
    if (canError)
        line("CAN ERROR");
    else if (!responses && c.replies)
        line("NO DATA");
    else if (responses && c.memory)
        src.remember(c.protocol + (c.automatic ? 16 : 0));
}
} // namespace gw
