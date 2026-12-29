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
    int v = 0;
    for (int i = 0; i < digits; i++) {
        char c = s[i];
        if (!isxdigit((unsigned char)c))
            return -1;
        v = v * 16 + (c <= '9' ? c - '0' : c - 'A' + 10);
    }
    return v;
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
    if (n >= sizeof(output) - size) {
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
    full = false;
    responses = wanted = 0;
    input[used] = 0;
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
        at(cmd + 2, cache, now);
    else
        obd(cmd, src, cache, now, mode);
    line("");
    put(">");
    if (full) {
        size = 0;
        line("BUFFER FULL");
        line("");
        put(">");
    }
}
void Elm::at(const char *s, const Emu &cache, Time now) {
    auto is = [&](const char *name) { return !strcmp(s, name); };
    auto &c = settings;
    if (is("Z") || is("WS") || is("I")) {
        if (!is("I"))
            c = {};
        return line("ELM327 v1.5");
    }
    if (is("@1"))
        return line("T2CAN OBDII");
    if (is("DP"))
        return line(c.automatic ? "AUTO, ISO 15765-4 (CAN 11/500)" : "ISO 15765-4 (CAN 11/500)");
    if (is("DPN"))
        return line(c.automatic ? "A6" : "6");
    if (is("RV")) {
        if (!fresh(cache, 4, now))
            return line("NO DATA");
        int tenths = (cache.pages[4].raw[2] * 27 + 50) / 100;
        char buf[24];
        snprintf(buf, sizeof buf, "%d.%dV", tenths / 10, tenths % 10);
        return line(buf);
    }
    if (is("D"))
        c = {};
    else if (is("E0") || is("E1"))
        c.echo = s[1] == '1';
    else if (is("L0") || is("L1"))
        c.lf = s[1] == '1';
    else if (is("S0") || is("S1"))
        c.spaces = s[1] == '1';
    else if (is("H0") || is("H1"))
        c.headers = s[1] == '1';
    else if (is("CAF0") || is("CAF1"))
        c.caf = s[3] == '1';
    else if (is("SP0") || is("SP6") || is("SPA6") || is("TP6") || is("TPA6")) {
        c.automatic = !is("SP6") && !is("TP6");
        c.tx = 0x7df;
        c.rx = -1;
    } else if (!strncmp(s, "SH", 2) && hexNumber(s + 2, 3) >= 0 && hexNumber(s + 2, 3) <= 0x7ff)
        c.tx = hexNumber(s + 2, 3);
    else if (is("CRA") || is("AR"))
        c.rx = -1;
    else if (!strncmp(s, "CRA", 3) && hexNumber(s + 3, 3) >= 0 && hexNumber(s + 3, 3) <= 0x7ff)
        c.rx = hexNumber(s + 3, 3);
    else if (!strncmp(s, "ST", 2) && hexNumber(s + 2, 2) >= 0) {
        int t = hexNumber(s + 2, 2);
        c.timeout = t ? t * 4 : 200;
    } else if (is("PC")) {
        c.tx = 0x7df;
        c.rx = -1;
    } else if (!(is("") || is("AT0") || is("AT1") || is("AT2") || is("CFC1") || is("AL") || is("NL") ||
                 is("M0") || is("M1") || is("D0") || is("CSM0") || is("FE")))
        return line("?");
    line("OK");
}
void Elm::response(int id, const uint8_t *bytes, int n) {
    auto &c = settings;
    if ((c.rx >= 0 && c.rx != id) || !bytes || n <= 0 || n > MaxPdu || (wanted && responses >= wanted))
        return;
    ++responses;
    char text[12];
    auto number = [&](int v) {
        snprintf(text, sizeof text, "%03X", v);
        put(text);
    };
    auto space = [&]() {
        if (c.spaces)
            put(" ");
    };
    auto octet = [&](int v) {
        snprintf(text, sizeof text, "%02X", v & 255);
        put(text);
    };
    bool multi = n > 7, simple = c.caf && !c.headers;
    if (multi && simple) {
        number(n);
        line("");
    }
    int offset = 0, seq = 0;
    while (offset < n) {
        bool first = offset == 0;
        int pci = multi && first ? 2 : 1, take = std::min(n - offset, 8 - pci);
        if (c.headers) {
            number(id);
            space();
        }
        if (!simple) {
            if (pci == 2) {
                octet(0x10 | (n >> 8));
                space();
                octet(n);
            } else
                octet(multi ? 0x20 | (seq & 15) : n);
            space();
        } else if (multi) {
            snprintf(text, sizeof text, "%X:", seq & 15);
            put(text);
            space();
        }
        for (int i = 0; i < take; i++) {
            if (i)
                space();
            octet(bytes[offset++]);
        }
        if (!c.caf)
            for (int i = take + pci; i < 8; i++) {
                space();
                octet(0);
            }
        line("");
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
    if (!settings.caf) {
        if (n < 2 || !q[0] || q[0] >= n)
            return line("?");
        n = q[0];
        ++q;
    }
    if (n > 7)
        return line("?");
    bool current = q[0] == 1 && n >= 2;
    bool custom = q[0] == 0x22 && n == 3;
    bool local = mode == ElmMode::Virtual || (mode == ElmMode::Hybrid && (current || custom));
    if (local && (settings.tx == 0x7df || settings.tx == 0x7e0)) {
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
                response(0x7e8, reply, pos);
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
                response(0x7e8, reply, k + 3);
        }
    } else if (!local && (settings.tx == 0x7df || (settings.tx >= 0x7e0 && settings.tx <= 0x7e7)) &&
               (current || (n == 1 && (q[0] == 3 || q[0] == 7 || q[0] == 0xa)) || (n == 2 && q[0] == 9) ||
                (n == 3 && q[0] == 2))) {
        src.query(*this, q, n);
    }
    if (!responses)
        line("NO DATA");
}
} // namespace gw
