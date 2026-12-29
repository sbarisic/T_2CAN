#include "gateway.hpp"
#include "capture.hpp"
#include "elm.hpp"
#include "../main/mcp_tx.hpp"
#include <cassert>
#include <vector>
#include <fstream>
#include <iterator>
#include <string>
#include <cstdio>
using namespace gw;
#undef assert
#define assert(expr)                                                                                         \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "%d failed %s\n", __LINE__, #expr);                                              \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)
struct Fake : Port {
    Time us = 10000;
    std::vector<Frame> sent, preview;
    Time now() override { return us; }
    bool enabled(uint8_t) override { return true; }
    bool transmit(const Frame &f, Source s) override {
        assert(s != Source::Preview);
        sent.push_back(f);
        return true;
    }
    void log(Source, const char *kind, const char *msg, const Frame *f) override {
        if (!strcmp(kind, "would_send"))
            preview.push_back(*f);
        if (!strcmp(kind, "fault"))
            printf("fault %s\n", msg);
    }
};
std::recursive_mutex m;
struct Pipe : Sink {
    std::vector<Frame> frames;
    std::string received, err;
    bool output(Frame &f) override {
        frames.push_back(f);
        return true;
    }
    void diagnostic(Link &, const char *error, int n) override;
};
void Pipe::diagnostic(Link &l, const char *e, int n) {
    if (e)
        err = e;
    if (n)
        received.assign((const char *)l.buf, n);
}
static void iso() {
    for (int bus = 0; bus < 2; bus++) {
        Pipe a, b;
        Transport tx(a), rx(b);
        Key k{0x700, (uint8_t)bus, bool(bus)}, p{0x708, (uint8_t)bus, bool(bus)};
        auto A = tx.add(p, k, 1), B = rx.add(k, p, 2);
        assert(A && B && !tx.add(k, p, 3));
        for (int n : {1, 7, 8, 22, 126, 1024}) {
            std::string data(n, '#');
            data.back() = '!';
            assert(tx.send(*A, (const uint8_t *)data.data(), n, 0, false));
            for (Time now = 0; now < 600000 && b.received != data; now += 2000) {
                tx.tick(now);
                for (auto f : a.frames)
                    rx.receive(f);
                a.frames.clear();
                rx.tick(now);
                for (auto f : b.frames)
                    tx.receive(f);
                b.frames.clear();
            }
            assert(b.received == data && a.err.empty() && b.err.empty());
        }
        uint8_t d[8]{};
        A->replyWait = 40000;
        assert(tx.send(*A, d, 8, 0, true));
        tx.tick(0);
        assert(A->waitingFC && A->deadline == 1000000);
        tx.receive({p, 51000, 0, 0, 8, {0x30, 0, 0}});
        tx.tick(52000);
        assert(A->sentAt == 52000 && A->deadline == 92000 && !A->len);
        tx.receive({p, 72000, 0, 0, 8, {0x10, 8, 1, 2, 3, 4, 5, 6}});
        assert(A->firstAt == 72000 && A->receiving && A->deadline == 1072000);
        tx.tick(73000);
        tx.receive({p, 94000, 0, 0, 8, {0x21, 7, 8}});
        assert(!A->busy() && a.received.size() == 8);
        a.frames.clear();
        assert(tx.send(*A, d, 8, 0, true));
        tx.tick(0);
        tx.tick(1000001);
        assert(!a.err.empty());
        auto f = a.frames.back();
        rx.passive = true;
        rx.receive(f);
        rx.tick(0);
        assert(b.frames.empty());
        f.data[0] = 0x22;
        rx.receive(f);
        assert(!b.err.empty());
    }
}
static void runProject() {
    Fake io;
    std::ifstream in("examples/corsa/project.json");
    std::string s((std::istreambuf_iterator<char>(in)), {});
    auto files = cJSON_Parse(s.c_str());
    assert(files);
    Runtime r(io, Source::Active, m), draft(io, Source::Preview, m);
    assert(r.load(files) && draft.load(files));
    cJSON_Delete(files);
    Frame f{{0x600, 0, false}, io.us, 0, 0, 8, {0xb8, 0x0b}};
    io.us += 20000;
    r.tick(io.us);
    assert(io.sent.empty());
    f.at = io.us;
    for (auto q : {&r, &draft}) {
        q->receive(f);
        assert(q->run(8));
        q->tick(io.us + 20000);
    }
    assert(io.sent.size() == 1 && io.preview.size() == 1);
    auto g = io.sent.front();
    char data[17];
    hex(g.data, g.len, data);
    assert(g.key.id == 0x102ca040 && g.key.ext && g.key.bus == 1 && !strcmp(data, "00002E0000000000"));
    char out[64];
    assert(r.invoke("rpm", "", out, sizeof out) && !strcmp(out, "3000"));
    io.us += 250000;
    r.tick(io.us);
    assert(io.sent.size() == 1 && r.stats.expired >= 1);
    assert(r.invoke("rpm", "", out, sizeof out) && !strcmp(out, "stale"));
    f.at = io.us;
    f.data[0] = 0xe8;
    f.data[1] = 3;
    r.receive(f);
    assert(r.run(1));
    io.us += 20000;
    r.tick(io.us);
    assert(io.sent.size() == 2 && io.sent.back().data[2] == 0x11);
    r.gap(0);
    r.tick(io.us + 20000);
    assert(io.sent.size() == 2);
}
static bool load(Runtime &r, const char *src, bool syntax = false) {
    auto f = cJSON_CreateObject();
    cJSON_AddStringToObject(f, "main", src);
    bool ok = r.load(f, syntax);
    cJSON_Delete(f);
    return ok;
}
static void examples() {
    Fake io;
    Runtime bench(io, Source::Active, m), monitor(io, Source::Active, m);
    auto open = [](Runtime &r, const char *path) {
        std::ifstream in(path);
        std::string src((std::istreambuf_iterator<char>(in)), {});
        auto f = cJSON_Parse(src.c_str());
        assert(f && r.load(f));
        cJSON_Delete(f);
    };
    Runtime native(io, Source::Active, m);
    open(native, "examples/emu-black/project.json");
    open(bench, "examples/bench/project.json");
    open(monitor, "examples/monitor/project.json");
    Frame f{{0x600, 0, false}, io.us, 0, 0, 8, {0xb8, 0x0b}};
    char data[20];
    native.receive(f);
    assert(native.invoke("rpm", "", data, sizeof data) && !strcmp(data, "3000"));
    char dash[100];
    assert(native.invoke("dashboard", "", dash, sizeof dash) && strstr(dash, "rpm=3000 km/h=-"));
    monitor.receive(f);
    assert(monitor.invoke("rpm", "", data, sizeof data) && !strcmp(data, "3000"));
    monitor.tick(io.us);
    assert(io.sent.empty());
    bench.receive(f);
    assert(bench.run(8));
    bench.tick(io.us);
    assert(io.sent.size() == 1 && io.sent.back().key.id == 0x411 && io.sent.back().key.bus == 1);
    bench.receive({{0x412, 1, false}, io.us, 0, 0, 1, {0x42}});
    assert(bench.run(8));
    bench.tick(io.us);
    assert(io.sent.size() == 2 && io.sent.back().key.id == 0x413 && io.sent.back().key.bus == 0 &&
           io.sent.back().data[0] == 0x42);
    bench.receive({{0x7e0, 1, false}, io.us, 0, 0, 3, {2, 1, 12}});
    assert(bench.run(8));
    bench.tick(io.us);
    hex(io.sent.back().data, 8, data);
    assert(io.sent.size() == 3 && io.sent.back().key.id == 0x7e8 && !strcmp(data, "04410C2EE0000000"));
}
static void emuBlack() {
    Fake io;
    Runtime r(io, Source::Active, m), other(io, Source::Preview, m);
    assert(load(r, R"(
        emu.configure(CAN_B,"v3",0x500,50)
        local read = emu.bind("rpm","pps","tps","map","inj_pw","iat","clt","speed","oil_pressure","battery","fuel_pump","knocking","gearbox_mode","pwm1","lambda_target","tc_drpm_raw")
        exports.check = function()
            local rpm,pps,tps,map,pw,iat,clt,v,oil,batt,pump,knock,mode,pwm,target,tc=read()
            assert(rpm==3000 and pps==30.5 and tps==42 and map==300 and pw==2 and iat==-10)
            assert(clt==-40 and v==260 and oil==4.5 and batt==13.5 and pump and knock==false)
            assert(mode==5 and pwm==77 and target==0.9 and tc==-100)
            assert(emu.read("ain1")==2.5 and emu.read("ain4")==5 and emu.read("ain6")==1.25)
            assert(emu.read("lambda")==1 and emu.read("ign_angle")==-2.5 and emu.read("dwell")==3)
            assert(emu.read("egt2")==800 and emu.read("err_dbw") and emu.read("ecu_temp")==-1)
            assert(emu.read("fuel_used")==12.34 and emu.read("fuel_pressure")==3)
            return "OK"
        end
        exports.fresh = function()
            local rpm,pps,tps=read()
            return tostring(rpm).."/"..tostring(tps)
        end
        local s=signal.create(50)
        local j=can.periodic(CAN_A,22,"",5,false,s)
        exports.refresh = function()
            local rpm,f=emu.sample("rpm")
            if not f then assert(rpm==nil) return "empty" end
            assert(f.bus==CAN_B and f.id==0x500)
            can.update(j,string.pack("<I2",rpm),s,f)
            return f.us
        end
    )"));
    assert(load(other, R"(
        emu.configure(CAN_A,"v2",0x600,250,"dbc")
        exports.check=function()
            assert(emu.read("tps")==30.5 and emu.read("lambda_target")==1)
            assert(emu.read("gearbox_mode")==2 and emu.read("pwm1")==90 and emu.read("brake_switch"))
            return "OK"
        end
    )"));
    auto check = [](Runtime &vm, const char *name, const char *expected) {
        char ans[64]{};
        assert(vm.invoke(name, "", ans, sizeof ans) && !strcmp(ans, expected));
    };
    Frame frames[] = {
        {{0x500, 1}, io.us, 0, 0, 8, {0xb8, 11, 61, 246, 44, 1, 124, 0}},
        {{0x501, 1}, io.us, 0, 0, 8, {0, 2, 0, 3, 0, 1, 0, 4}},
        {{0x502, 1}, io.us, 0, 0, 8, {4, 1, 101, 80, 72, 48, 216, 255}},
        {{0x503, 1}, io.us, 0, 0, 8, {251, 60, 128, 200, 0, 2, 32, 3}},
        {{0x504, 1}, io.us, 0, 0, 8, {3, 255, 244, 1, 0, 2, 128, 30}},
        {{0x505, 1}, io.us, 0, 0, 8, {84, 100, 156, 255, 20, 0, 5, 7}},
        {{0x506, 1}, io.us, 0, 0, 8, {0, 0, 0, 1, 1, 2, 3, 1}},
        {{0x507, 1}, io.us, 0, 0, 8, {0, 1, 77, 0xa5, 90, 75, 210, 4}},
    };
    auto bad = frames[0];
    bad.rtr = true;
    r.receive(bad);
    bad.rtr = false;
    bad.len = 7;
    r.receive(bad);
    bad.len = 8;
    bad.key.ext = true;
    r.receive(bad);
    bad.key = {0x500, 0};
    r.receive(bad);
    bad.key = {0x508, 1};
    r.receive(bad);
    check(r, "fresh", "nil/nil");
    for (auto f : frames) {
        r.receive(f);
        f.key = {f.key.id + 0x100, 0};
        if (f.key.id == 0x607) {
            f.data[2] = 2;
            f.data[3] = 128;
        }
        other.receive(f);
    }
    check(r, "check", "OK");
    check(other, "check", "OK");
    io.us += 20000;
    check(r, "refresh", "10000");
    r.tick(io.us);
    assert(io.sent.size() == 1 && io.sent[0].data[0] == 0xb8);
    auto later = frames[5];
    later.at = io.us;
    r.receive(later);
    io.us += 30000;
    check(r, "fresh", "nil/42.0");
    check(r, "refresh", "empty");
    r.tick(io.us);
    assert(io.sent.size() == 1);
    r.gap(0);
    check(r, "fresh", "nil/42.0");
    r.gap(1);
    r.receive(later);
    check(r, "fresh", "nil/nil");
    for (int i = 0; i < 80000; i++) {
        auto f = frames[i % 8];
        f.at = ++io.us;
        r.receive(f);
    }
    check(r, "check", "OK");
    assert(!r.stats.queued && !r.stats.events && !r.stats.drops && !r.nw && !r.nf);
    puts("EMU replay: 80000 frames, zero subscription events, watches or drops");
    for (auto script :
         {"emu.configure(0,'v3',0x7f9)", "emu.configure(2,'v3')", "emu.configure(0,'v1')",
          "emu.configure(0,'v2',0,0)", "emu.configure(0,'v2') emu.bind('pps')", "emu.read('rpm')",
          "emu.configure(0,'v2') emu.configure(1,'v3')", "emu.configure(0,'v3') emu.bind('typo')"}) {
        Runtime invalid(io, Source::Preview, m);
        assert(!load(invalid, script));
    }
}
static void expiry() {
    Fake io;
    Runtime r(io, Source::Active, m);
    assert(load(r, R"(
      local s=signal.create(25)
      local j=can.periodic(1,111,"",10,false,s)
      can.fallback(j,"F")
      local n=0
      can.on_gap(function(b, count) n=n+count end)
      can.subscribe(0,22,function(f) can.update(j,f.data,s) end)
      exports.count=function() return n end
    )"));
    auto step = [&]() {
        io.us += 10000;
        assert(r.run(8));
        r.tick(io.us);
    };
    step();
    assert(io.sent.empty());
    auto f = Frame{{22, 0, false}, io.us, 0, 0, 1, {'A'}};
    r.receive(f);
    step();
    step();
    step();
    assert(io.sent.size() == 3 && io.sent[0].data[0] == 'A' && io.sent[1].data[0] == 'A' &&
           io.sent[2].data[0] == 'F');
    r.gap(1);
    r.gap(0);
    r.receive(f);
    step();
    char s[8];
    assert(r.invoke("count", "", s, sizeof s) && !strcmp(s, "2") && io.sent.size() == 3);
    f.at = io.us;
    r.receive(f);
    step();
    assert(io.sent.size() == 4 && io.sent.back().data[0] == 'A');
}
static void loadTest() {
    Fake io;
    Runtime active(io, Source::Active, m), preview(io, Source::Preview, m);
    const char *script = R"(
        local w=can.watch(0,0x600)
        local ttl=signal.create(250)
        local j=can.periodic(1,0x102CA040,"",20,true,ttl)
        local count=0
        can.subscribe(0,0x600,function(f)
            count=count+1
            can.update(j,f.data,ttl)
        end)
        exports.count=function() return count end
    )";
    assert(load(active, script) && load(preview, script));
    // Simulate 600 s at 2,000 frames/s, zero wall-clock pacing.
    for (unsigned i = 1; i <= 1200000; i++) {
        io.us += 500;
        Frame f{{0x600, 0, false}, io.us, 0, i, 8};
        memcpy(f.data, &i, sizeof i);
        for (auto r : {&active, &preview}) {
            r->receive(f);
            if (i % 2 == 0) {
                assert(r->run(16));
                r->tick(io.us);
            }
        }
    }
    for (auto r : {&active, &preview}) {
        char n[32];
        assert(r->invoke("count", "", n, sizeof n) && !strcmp(n, "1200000"));
        assert(r->stats.drops == 0 && r->stats.replaced == 1199999 && r->stats.missed == 0);
    }
    assert(io.sent.size() == 30000 && io.preview.size() == 30000);
    for (unsigned i = 0; i < io.sent.size(); i++) {
        unsigned actual;
        memcpy(&actual, io.sent[i].data, sizeof actual);
        assert(actual == (i + 1) * 40);
    }
    printf("Simulation: 1200000 RX x 2 runtimes, 30000 scheduled, 30000 preview, Lua peak %zu bytes\n",
           active.mem.peak);
}
static void carScanner() {
    struct Mock : ElmSource {
        Runtime *r = nullptr;
        unsigned sent = 0;
        bool custom(uint16_t id, uint16_t &out) override { return r->readDid(id, out); }
        void query(Elm &elm, const uint8_t *q, int n) override {
            ++sent;
            uint8_t data[] = {uint8_t(q[0] + 0x40), 0, 0};
            elm.response(0x7e8, data, 3);
            elm.response(0x7e9, data, 3);
        }
    } source;
    Fake io;
    Runtime script(io, Source::Active, m);
    assert(load(script, R"(obd.pid(0x22,0x2001,function() return 12.34 end,"u16",100)
      obd.pid(0x22,0x2002,function() return nil end))"));
    source.r = &script;
    Emu cache;
    cache.bus = 0;
    cache.v3 = true;
    cache.ttl = 250000;
    Elm elm;
    auto mode = ElmMode::Virtual;
    auto command = [&](std::string cmd, const std::string &expected) {
        for (auto c : cmd)
            assert(!elm.feed(c));
        assert(elm.feed('\r'));
        elm.execute(source, cache, io.us, mode);
        if (std::string(elm.output) != expected + "\r\r>")
            printf("ELM %s got %s\n", cmd.c_str(), elm.output);
        assert(std::string(elm.output) == expected + "\r\r>");
    };
    command("ATZ", "ATZ\rELM327 v1.5");
    command("ate0", "ate0\rOK");
    command("\nATL0", "OK");
    auto &timing = elm.settings;
    assert(timing.adaptive == 1 && timing.waitMs() == 200 && !timing.allowLong);
    command("ATAT0", "OK");
    timing.observe(1000);
    assert(timing.adaptive == 0 && timing.waitMs() == 200);
    command("AT AT1", "OK");
    timing.observe(10000);
    assert(timing.adaptive == 1 && timing.waitMs() == 40);
    timing.observe(50000);
    assert(timing.waitMs() == 120);
    timing.observe(1000);
    assert(timing.waitMs() == 100);
    timing.observe(-1);
    assert(timing.waitMs() == 200);
    command("ATAT2", "OK");
    timing.observe(10000);
    assert(timing.waitMs() == 23);
    command("ATST04", "OK");
    timing.observe(80000);
    assert(timing.waitMs() == 16);
    command("ATST00", "OK");
    assert(timing.waitMs() == 200);
    timing.observe(22000);
    command("ATSH7E0", "OK");
    assert(timing.waitMs() == 200);
    command("ATAT3", "?");
    command("AT AL", "OK");
    assert(timing.allowLong);
    command("ATD", "OK");
    assert(!timing.allowLong && timing.adaptive == 1 && timing.waitMs() == 200);
    command("ATE0", "ATE0\rOK");
    command("ATSP0", "OK");
    command("ATDPN", "A6");
    command("01 00 1", "41 00 08 3E 80 01");
    command("0120", "41 20 00 00 20 01");
    command("0140", "41 40 50 80 40 10");
    command("010C", "NO DATA");
    cache.receive({{0x600, 0}, io.us, 0, 1, 8, {0xb8, 11, 100, 246, 44, 1, 124, 0}});
    cache.receive({{0x602, 0}, io.us, 0, 1, 8, {60, 0, 100, 86, 72, 48, 90, 0}});
    cache.receive({{0x603, 0}, io.us, 0, 1, 8, {246, 60, 128}});
    cache.receive({{0x604, 0}, io.us, 0, 1, 8, {3, 251, 244, 1, 128, 0, 32, 55}});
    cache.receive({{0x605, 0}, io.us, 0, 1, 8, {40}});
    cache.receive({{0x607, 0}, io.us, 0, 1, 8, {0, 1, 77, 5, 90}});
    command("010C", "41 0C 2E E0");
    command("", "41 0C 2E E0");
    command("010C050D", "008\r0: 41 0C 2E E0 05 82\r1: 0D 3C");
    command("010C050D0F110E0C", "?");
    command("ATAL", "OK");
    command("010C050D0F110E0C", "011\r0: 41 0C 2E E0 05 82\r1: 0D 3C 0F 1E 11 33 0E\r2: 76 0C 2E E0");
    command("010C050D0F110E0C05", "?");
    command("ATNL", "OK");
    command("010C050D0F110E0C", "?");
    command("010B", "NO DATA");
    command("221010", "62 10 10 01 2C");
    command("010F", "41 0F 1E");
    command("0111", "41 11 33");
    command("0149", "41 49 80");
    command("ATRV", "13.5V");
    command("0142", "41 42 34 BC");
    command("221001", "62 10 01 01 C2");
    command("221005", "62 10 05 07 D0");
    command("221007", "62 10 07 03 84");
    command("22100F", "62 10 0F 03 E8");
    command("22100B", "62 10 0B 00 01");
    command("22100D", "62 10 0D 00 23");
    command("222001", "62 20 01 04 D2");
    command("222002", "NO DATA");
    command("ATH1", "OK");
    command("ATS0", "OK");
    command("010C", "7E804410C2EE0");
    command("ATCAF0", "OK");
    command("02010C", "7E804410C2EE0000000");
    command("ATCAF1", "OK");
    command("ATCRA7E9", "OK");
    command("010C", "NO DATA");
    command("ATCRA", "OK");
    command("ATH0", "OK");
    command("ATS1", "OK");
    command("ATSH7E0", "OK");
    command("010C", "41 0C 2E E0");
    command("03", "NO DATA");
    assert(!source.sent);
    mode = ElmMode::Hybrid;
    command("010C", "41 0C 2E E0");
    command("03", "43 00 00\r43 00 00");
    assert(source.sent == 1);
    mode = ElmMode::Physical;
    command("01001", "41 00 00");
    command("04", "NO DATA");
    command("1003", "NO DATA");
    command("220011", "NO DATA");
    command("ATSH123", "OK");
    command("0100", "NO DATA");
    assert(source.sent == 2);
    command("ATSP6", "OK");
    command("ATAL", "OK");
    command("010C050D0F110E0C", "NO DATA"); // No segmented functional broadcasts
    command("ATSH7E0", "OK");
    command("010C050D0F110E0C1", "41 00 00");
    command("0400000000000000", "NO DATA");
    command("ATNL", "OK");
    command("010C050D0F110E0C", "?");
    assert(source.sent == 3);
    // One maximum PDU rendered with CAN headers and spaces exceeds 4 KiB.
    uint8_t large[MaxPdu]{};
    for (bool allow : {false, true}) {
        Elm session;
        session.settings.headers = true;
        session.settings.allowLong = allow;
        session.response(0x7e8, large, sizeof large);
        assert(session.full != allow);
        if (allow)
            assert(session.size > 4096 && session.size < sizeof session.output);
    }
    command(std::string(200, '1'), "?");
    command("", "?");
    command("xx", "?");
    mode = ElmMode::Virtual;
    command("ATSP6", "OK");
    io.us += 250000;
    command("010C", "NO DATA");
    cache.receive({{0x600, 0}, io.us, 0, 2, 8, {0xb8, 11}});
    cache.gap(0);
    command("010C", "NO DATA");
    puts("ELM virtual ECU, protocol state, Lua, hybrid and physical request restrictions passed");
}
static void elmCan() {
    struct Source : ElmSource {
        int saved = 0, rateValue = 500000;
        bool passive = true;
        int calls = 0;
        bool custom(uint16_t, uint16_t &) override { return false; }
        bool counters(int &t, int &r) override {
            t = 0x9a;
            r = 3;
            return true;
        }
        void query(Elm &, const uint8_t *, int) override { calls++; }
        void remember(int value) override { saved = value; }
        int recall() const override { return saved; }
        int rate() const override { return rateValue; }
        bool silent() const override { return passive; }
    } src;
    Elm elm;
    auto &c = elm.settings;
    auto run = [&](std::string text, const char *reply = "OK", ElmMode mode = ElmMode::Virtual) {
        for (char b : text)
            assert(!elm.feed(b));
        assert(elm.feed('\r'));
        elm.execute(src, {}, 1000000, mode);
        std::string expected = reply ? (*reply ? std::string(reply) + "\r\r>" : "\r>") : "";
        if (expected != elm.output)
            printf("Unexpected result for %s: %s\n", text.c_str(), elm.output);
        assert(expected == elm.output);
    };
    run("ATE0", "ATE0\rOK");
    run("ATCS", "T:9A R:03");
    run("ATSP7");
    run("ATDPN", "7");
    run("ATDP", "ISO 15765-4 (CAN 29/500)");
    run("ATH1");
    run("0100", "18 DA F1 10 06 41 00 08 3E 80 01");
    run("ATSH18DA10F1");
    run("ATD1");
    run("ATS0");
    run("0100", "18DAF1108064100083E8001");
    run("ATV1");
    run("0100", "18DAF1107064100083E8001");
    run("ATIA", "Y");
    run("ATPC");
    run("ATIA", "N");
    run("ATCP19");
    run("ATSHDA10F1");
    run("ATTAF9");
    run("ATSHDA10F9");
    run("ATCEA04");
    run("ATCERF2");
    run("0100", "19DAF9108F2064100083E8001");
    run("ATCRA19DAF91X");
    run("ATFT11");
    run("0100", "NO DATA");
    run("ATFT10");
    run("ATRAF9");
    run("0100", "19DAF9108F2064100083E8001");
    run("ATSR70");
    run("0100", "NO DATA");
    run("ATAR");
    run("ATFT");
    run("ATCEA");
    run("ATD0");
    run("ATV0");
    run("ATCF19DAF911");
    run("ATCM1FFFFFFF");
    run("0100", "NO DATA");
    run("ATCM1FFFFFF0");
    run("0100", "19DAF910064100083E8001");
    run("ATCRA");
    run("ATR0", "OK");
    run("0100", "");
    run("ATR1");
    run("ATTP9");
    run("ATDP", "ISO 15765-4 (CAN 29/250)");
    run("0100", "CAN ERROR", ElmMode::Physical);
    assert(src.calls == 0 && src.saved == 7);
    run("ATWS", "ELM327 v1.5");
    run("ATE0", "ATE0\rOK");
    run("ATDPN", "7");
    run("ATSP00");
    assert(src.saved == 0);
    run("ATTP8");
    run("ATDP", "ISO 15765-4 (CAN 11/250)");
    run("ATMA", "CAN ERROR");
    run("ATTPA6");
    run("ATDPN", "A6");
    run("ATCTM5");
    run("ATST10");
    assert(c.waitMs() == 320);
    run("ATCTM1");
    assert(c.waitMs() == 64);
    run("ATSP5", "?");
    run("ATSPA", "?");
    run("ATFCSM1", "?");
    run("ATFCSH7E1");
    run("ATFCSD30010A");
    run("ATFCSM1");
    Frame f{};
    assert(c.flowFrame(f, 0, true) && f.key.id == 0x7e1 && f.data[2] == 10);
    assert(!c.flowFrame(f, 0, false));
    run("ATFCSM2");
    assert(c.flowFrame(f, 0, true) && f.key.id == 0x7e0 && f.data[1] == 1);
    run("ATFCSM9");
    assert(c.flowFrame(f, 0, false) && f.key.id == 0x7e1);
    run("ATFCSMA");
    assert(c.flowFrame(f, 0, false) && f.key.id == 0x7e0);
    run("ATFCSM8");
    assert(c.flowFrame(f, 0, false) && f.data[0] == 0x30 && f.data[1] == 0);
    run("ATCFC0");
    assert(!c.flowFrame(f, 0, true));
    run("ATCFC1");
    run("ATFCSM1");
    run("ATFCSD001122");
    assert(!c.flowFrame(f, 0, true));
    run("ATFCSM0");
    run("ATFCSMF", "?");
    run("ATFCSD300000000000", "?");
    run("ATSHXYZ", "?");
    run("ATCRA1234", "?");
    run("ATH1");
    run("ATCAF0");
    run("ATD1");
    run("ATMA", nullptr);
    elm.monitorFrame({{0x612, 0}, 0, 0, 0, 2, {0xab, 0xcd}});
    assert(!strcmp(elm.output, "612 2 AB CD\r"));
    elm.stopMonitor();
    assert(!strcmp(elm.output, "STOPPED\r\r>"));
    run("ATMR07", nullptr);
    elm.monitorFrame({{0x612, 0}, 0, 0, 0, 1, {0}});
    elm.monitorFrame({{0x712, 0}, 0, 0, 0, 1, {1}});
    assert(!strcmp(elm.output, "712 1 01\r"));
    elm.stopMonitor(true);
    assert(!strcmp(elm.output, "BUFFER FULL\r\r>"));
    run("ATMT10", nullptr);
    elm.monitorFrame({{0x612, 0}, 0, 0, 0, 1, {0}});
    elm.monitorFrame({{0x610, 0}, 0, 0, 0, 1, {2}});
    assert(!strcmp(elm.output, "610 1 02\r"));
    elm.stopMonitor();
    src.passive = false;
    run("ATCSM1");
    run("ATMA", "CAN ERROR");
    run("ATCSM0");
    run("ATSP7");
    run("ATMRF1", nullptr);
    elm.monitorFrame({{0x18daf110, 0, true}, 0, 0, 0, 1, {3}});
    assert(!strcmp(elm.output, "18 DA F1 10 1 03\r"));
    elm.stopMonitor();

    for (int proto : {6, 7, 8, 9}) {
        for (int prefix : {0, 1}) {
            Fake io;
            ElmExchange x;
            Elm session;
            auto &o = session.settings;
            o.select(proto, proto < 8 ? 500000 : 250000);
            bool ext = proto % 2;
            int ecu = ext ? 0x10 : 0;
            o.variable = true;
            if (prefix)
                o.address = 0x04;
            uint8_t q[] = {9, 2};
            assert(x.begin(session, 1, q, 2, 9, 0, io));
            auto req = io.sent.back();
            assert(req.key.ext == ext && req.key.id == (ext ? 0x18db33f1 : 0x7df));
            assert(req.len == 3 + prefix && req.data[prefix] == 2 && req.data[prefix + 1] == 9);
            Key rx{ext ? 0x18daf110U : 0x7e8U, 1, ext};
            assert(x.owns(rx));
            Frame ff{rx, 5000, 0, 0, 8, {0x10, 0x0a, 0x49, 2, 1, 2, 3, 4}};
            Frame cf{rx, 12000, 0, 0, 8, {0x21, 5, 6, 7, 8}};
            if (prefix) {
                memmove(ff.data + 1, ff.data, 7);
                ff.data[0] = 0xf1;
                cf.data[0] = 0xf1;
                cf.data[1] = 0x21;
                cf.data[2] = 4;
                for (int i = 3; i < 7; ++i)
                    cf.data[i] = i + 2;
            }
            x.receive(ff);
            x.tick(5500, io);
            auto fc = io.sent.back();
            assert(io.sent.size() == 2 && fc.key.id == uint32_t(o.directedId(ecu)) &&
                   fc.data[prefix] == 0x30);
            if (prefix)
                assert(fc.data[0] == 4);
            x.receive(cf);
            x.tick(201000, io);
            assert(!x.active);
            x.finish(session);
            assert(session.responses == 1 && x.answers[0].bytes[9] == 8 && o.waitMs() == 40);
            o.tx = o.directedId(ecu);
            o.allowLong = true;
            uint8_t multi[] = {1, 0, 0, 0, 0, 0, 5, 6};
            assert(x.begin(session, 1, multi, 8, 10, 220000, io));
            assert(io.sent.back().data[prefix] == 0x10);
            Frame grant{rx, 240000, 0, 0, 8, {0x30, 0, 0}};
            if (prefix) {
                grant.data[0] = 0xf1;
                grant.data[1] = 0x30;
            }
            x.receive(grant);
            x.tick(241000, io);
            assert(x.sent && io.sent.back().data[prefix] == 0x21 && io.sent.back().data[2 + 2 * prefix] == 6);
            x.tick(300000, io);
            assert(!x.active);
        }
    }
    puts("CAN 6-9, header/filter/monitor commands, ISO-TP addressing, segmentation and flow control passed");
}
static void wireless() {
    using namespace gw::capture;
    Buffer<256> ring;
    Packet p{};
    p.collect(ring, {});
    assert(p.bytes() == 64 && p.header.cursor == 0 && p.header.count == 0);
    Frame f{{0x123456, 1, true}, 123456, 0, 65538, 3, {0x01, 0xaa, 0xfe, 0xff}};
    ring.push(encode(f, 0, f.at));
    f.rtr = true;
    ring.push(encode(f, Tx, f.at + 1));
    ring.push(encode(Frame{}, Gap, 123458));
    p.collect(ring, {});
    assert(p.bytes() == 136 && p.header.count == 3 && p.header.cursor == 3);
    auto bytes = reinterpret_cast<unsigned char *>(&p);
    assert(!memcmp(bytes, "T2C1", 4) && bytes[4] == 64 && bytes[6] == 3 && bytes[8] == 3);
    char hexdata[49];
    hex(bytes + 64, 24, hexdata);
    assert(!strcmp(hexdata, "40E2010000000000563412000200030301AAFE0000000000"));
    assert(p.records[1].flags == 15 && !p.records[1].data[0] && p.records[2].flags == Gap);
    Packet filtered{};
    filtered.collect(ring, {0, 0x600});
    assert(filtered.header.count == 1 && filtered.records[0].flags == Gap && filtered.header.cursor == 3);
    for (unsigned i = 0; i < 300; ++i) {
        f.key = {0x600 + (i % 4), uint8_t(i & 1), false};
        f.rtr = false;
        f.seq = i;
        ring.push(encode(f, 0, i));
    }
    auto resume = p.header.cursor;
    p.collect(ring, {});
    assert(p.header.count == 160 && p.header.lost == 44 && p.records[0].seq == 44);
    p.collect(ring, {});
    assert(p.header.count == 96 && p.header.lost == 0 && p.records[95].seq == 299 &&
           p.header.cursor == ring.head());
    filtered.header.cursor = resume;
    filtered.collect(ring, {1, 0x603});
    assert(filtered.header.count == 64 && filtered.header.lost == 44);
    for (unsigned i = 0; i < 64; i++)
        assert(filtered.records[i].seq == 47 + 4 * i);
    Buffer<1024> fast;
    Packet stream{};
    for (int i = 0; i < 10000; ++i) {
        for (int j = 0; j < 100; ++j)
            fast.push(encode(f, 0, i * 100 + j));
        stream.collect(fast, {});
        assert(stream.header.count == 100 && !stream.header.lost &&
               stream.records[99].us == stream.header.cursor - 1);
    }
    assert(stream.header.cursor == 1000000);
    puts(
        "Wireless CAN replay passed: 1000000 records, wire format, wrapping, filters, gaps, cursor recovery");
}
static void mcpCompletion() {
    using mcp::Result;
    // The IRQ snapshot has RX0IF and a sticky MERRF. TX completes while
    // RX is being drained, before the next TXB0CTRL read.
    uint8_t flags = 0x81;
    assert((flags & mcp::interrupts) == 1);
    auto result = mcp::completion([&](uint8_t reg, uint8_t &value) {
        if (reg == 0x30) {
            flags |= mcp::txFlag;
            value = 0;
        } else {
            assert(reg == 0x2c);
            value = flags;
        }
        return true;
    });
    assert(result == Result::sent);
    auto sample = [](uint8_t control, uint8_t irq, int fail = -1) {
        return mcp::completion([&](uint8_t reg, uint8_t &value) {
            value = reg == 0x30 ? control : irq;
            return reg != fail;
        });
    };
    assert(sample(8, 4) == Result::pending);
    assert(sample(0, 0x80) == Result::failed);
    for (int bit : {0x10, 0x20, 0x40})
        assert(sample(bit, 4) == Result::failed);
    for (int reg : {0x30, 0x2c})
        assert(sample(0, 4, reg) == Result::pending);
}
int main() {
    mcpCompletion();
    wireless();
    setvbuf(stdout, nullptr, _IONBF, 0);
    puts("iso");
    iso();
    puts("project");
    runProject();
    puts("filters");
    Fake io;
    Runtime r(io, Source::Active, m);
    assert(load(r, R"(local w=can.watch(0,12)
 local v=""
 can.subscribe(0,12,function(f) v=v..f.data end)
 exports.get=function() return v..can.latest(w).data end)"));
    Frame f{{12, 0, false}, 100, 0, 1, 1, {'A'}};
    r.receive(f);
    f.data[0] = 'B';
    r.receive(f);
    f.data[0] = 'C';
    f.key.bus = 1;
    r.receive(f);
    f.key = {12, 0, true};
    r.receive(f);
    assert(r.run(10));
    char out[32];
    assert(r.invoke("get", "", out, sizeof out) && !strcmp(out, "ABB"));
    assert(r.stats.replaced == 1);
    f.key.ext = false;
    for (int i = 0; i < 300; i++)
        r.receive(f);
    assert(r.stats.drops > 0 && r.stats.gaps > 0);
    for (auto script : {"while true do end", "local a=string.rep('x',1000000)", "can.send(0,1,'')",
                        "error('fail')", "require('missing')", "invalid ###"}) {
        puts(script);
        Runtime broken(io, Source::Preview, m);
        assert(!load(broken, script));
    }
    Runtime syntax(io, Source::Preview, m);
    assert(load(syntax, "error('not executed')", true));
    examples();
    emuBlack();
    carScanner();
    elmCan();
    expiry();
    loadTest();
    puts("gateway tests passed");
}
