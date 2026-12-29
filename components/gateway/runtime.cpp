#include "gateway.hpp"
#include <cstdlib>
#include <cstdio>
#include <algorithm>
namespace gw {
using Guard = std::lock_guard<std::recursive_mutex>;
static Runtime &self(lua_State *L) {
    return **static_cast<Runtime **>(lua_getextraspace(L));
}
static void *allocate(void *ud, void *p, size_t old, size_t n) {
    auto &m = *static_cast<Memory *>(ud);
    if (!p)
        old = 0;
    if (!n) {
        free(p);
        m.used -= old;
        return nullptr;
    }
    if (n > m.cap - m.used + old)
        return nullptr;
    auto q = realloc(p, n);
    if (q) {
        m.used = m.used - old + n;
        m.peak = std::max(m.used, m.peak);
    }
    return q;
}
static void hook(lua_State *L, lua_Debug *) {
    auto &r = self(L);
    if (--r.budget <= 0 || r.io.now() > r.limit) {
        r.quota = true;
        luaL_error(L, "execution budget exceeded");
    }
}
Runtime::~Runtime() {
    if (L)
        lua_close(L);
}
void Runtime::fail(const char *msg) {
    Guard g(lock);
    if (failed)
        return;
    failed = true;
    snprintf(error, sizeof error, "%s", msg ? msg : "Lua failure");
    publish("fault", error);
}
bool Runtime::call(int args, int returns) {
    budget = assembling ? 1000 : 80;
    limit = io.now() + (assembling ? 150000 : 5000);
    lua_sethook(L, hook, LUA_MASKCOUNT, 500);
    int status = lua_pcall(L, args, returns, 0);
    lua_sethook(L, nullptr, 0, 0);
    if (status != LUA_OK || quota) {
        fail(lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "Lua exception");
        lua_settop(L, 0);
        return false;
    }
    return !failed;
}
static int number(lua_State *L, int arg, int min, int max) {
    lua_Integer n = luaL_checkinteger(L, arg);
    if (n < min || n > max)
        luaL_error(L, "argument %d out of range", arg);
    return int(n);
}
static Time millis(lua_State *L, int arg) {
    return Time(number(L, arg, 1, 86400000)) * 1000;
}
static Key address(lua_State *L, int start = 1, int ext = 0) {
    int bus = number(L, start, 0, 1);
    auto id = uint32_t(number(L, start + 1, 0, 0x1fffffff));
    return {id, uint8_t(bus), id > 0x7ff || (ext && lua_toboolean(L, ext))};
}
static int ref(lua_State *L, int at) {
    luaL_checktype(L, at, LUA_TFUNCTION);
    lua_pushvalue(L, at);
    return luaL_ref(L, LUA_REGISTRYINDEX);
}
static void initOnly(lua_State *L) {
    if (!self(L).assembling)
        luaL_error(L, "register at initialization");
}
static void activeOnly(lua_State *L) {
    if (self(L).assembling)
        luaL_error(L, "cannot transmit at initialization");
}
static int registerPid(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    number(L, 1, 0x22, 0x22);
    int id = number(L, 2, 0x2000, 0x2fff);
    if (r.ndid >= 16)
        return luaL_error(L, "PID limit");
    for (int i = 0; i < r.ndid; ++i)
        if (r.dids[i].id == id)
            return luaL_error(L, "duplicate PID");
    if (strcmp(luaL_optstring(L, 4, "u16"), "u16"))
        return luaL_error(L, "expected u16");
    double scale = luaL_optnumber(L, 5, 1);
    if (!(scale > 0 && scale <= 1000000))
        return luaL_error(L, "invalid PID scale");
    int callback = ref(L, 3);
    r.dids[r.ndid++] = {uint16_t(id), callback, scale};
    return 0;
}
bool Runtime::readDid(uint16_t id, uint16_t &out) {
    if (!L || failed || assembling)
        return false;
    for (int i = 0; i < ndid; ++i) {
        auto &d = dids[i];
        if (d.id != id)
            continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, d.ref);
        if (!call(0, 1))
            return false;
        int valid = 0;
        double value = lua_tonumberx(L, -1, &valid) * d.scale;
        lua_pop(L, 1);
        if (!valid || !(value >= 0 && value < 65535.5))
            return false;
        out = uint16_t(value + 0.5);
        return true;
    }
    return false;
}
static int watch(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    if (r.nw >= 64)
        return luaL_error(L, "watch limit");
    auto k = address(L, 1, 3);
    int idx = r.nw++;
    r.watches[idx].key = k;
    lua_pushinteger(L, idx);
    return 1;
}
static int onGap(lua_State *L) {
    initOnly(L);
    auto &r = self(L);
    if (r.gapRef)
        return luaL_error(L, "only one gap handler");
    r.gapRef = ref(L, 1);
    return 0;
}
static int subscribe(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    if (r.nf >= 64)
        return luaL_error(L, "filter limit");
    auto k = address(L, 1, 4);
    uint32_t mask = lua_isnoneornil(L, 5) ? 0x1fffffff : number(L, 5, 0, 0x1fffffff);
    r.filters[r.nf++] = {k, mask, ref(L, 3)};
    return 0;
}
static void field(lua_State *L, const char *name, lua_Integer n) {
    lua_pushinteger(L, n);
    lua_setfield(L, -2, name);
}
static void pushFrame(lua_State *L, const Frame &f) {
    lua_createtable(L, 0, 10);
    field(L, "bus", f.key.bus);
    field(L, "id", f.key.id);
    field(L, "seq", f.seq);
    field(L, "us", f.at);
    field(L, "dlc", f.len);
    field(L, "age_ms", (self(L).io.now() - f.at) / 1000);
    lua_pushboolean(L, f.key.ext);
    lua_setfield(L, -2, "ext");
    lua_pushboolean(L, f.rtr);
    lua_setfield(L, -2, "rtr");
    lua_pushlstring(L, (const char *)f.data, f.rtr ? 0 : f.len);
    lua_setfield(L, -2, "data");
}
static int latest(lua_State *L) {
    auto &r = self(L);
    int idx = number(L, 1, 0, r.nw - 1);
    Watch copy;
    {
        Guard g(r.lock);
        copy = r.watches[idx];
    }
    if (!copy.seen)
        return 0;
    pushFrame(L, copy.latest);
    return 1;
}
static Frame frame(lua_State *L, int start, int ext) {
    Frame f{};
    f.key = address(L, start, ext);
    size_t n;
    auto p = luaL_checklstring(L, start + 2, &n);
    if (n > 8)
        luaL_error(L, "classic CAN payload exceeds 8 bytes");
    f.at = self(L).io.now();
    f.len = n;
    memcpy(f.data, p, n);
    return f;
}
static int send(lua_State *L) {
    activeOnly(L);
    auto &r = self(L);
    auto f = frame(L, 1, 4);
    bool ok = false;
    {
        Guard g(r.lock);
        if (!r.owns(f.key) &&
            (r.source == Source::Preview || (!r.io.reserved(f.key) && r.io.enabled(f.key.bus))))
            if (auto *p = r.outbox.push()) {
                *p = f;
                ok = true;
            }
    }
    lua_pushboolean(L, ok);
    return 1;
}
static int periodic(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    if (r.nj >= MaxTimers)
        return luaL_error(L, "periodic limit");
    Job j{};
    j.frame = frame(L, 1, 5);
    j.period = millis(L, 4);
    if (r.owns(j.frame.key))
        return luaL_error(L, "ID already owned");
    for (int i = 6; i <= lua_gettop(L); i++)
        j.deps |= 1ULL << number(L, i, 0, r.ns - 1);
    j.next = r.io.now() + j.period;
    int idx = r.nj++;
    r.jobs[idx] = j;
    lua_pushinteger(L, idx);
    return 1;
}
static int fallback(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    auto &job = r.jobs[number(L, 1, 0, r.nj - 1)];
    size_t n;
    auto p = luaL_checklstring(L, 2, &n);
    if (!job.deps || n > 8)
        return luaL_error(L, "expected a dependent job and 0 to 8 bytes");
    job.fallback.key = job.frame.key;
    job.fallback.len = n;
    memcpy(job.fallback.data, p, n);
    job.hasFallback = true;
    return 0;
}
static int update(lua_State *L) {
    auto &r = self(L);
    int idx = number(L, 1, 0, r.nj - 1);
    size_t n;
    auto p = luaL_checklstring(L, 2, &n);
    if (n > 8)
        return luaL_error(L, "CAN payload too long");
    int signal = lua_isnoneornil(L, 3) ? -1 : number(L, 3, 0, r.ns - 1);
    Time at = r.arrival;
    int bus = r.inputBus;
    if (signal >= 0 && lua_istable(L, 4)) {
        lua_getfield(L, 4, "us");
        at = luaL_checkinteger(L, -1);
        lua_getfield(L, 4, "bus");
        bus = number(L, -1, 0, 1);
    }
    if (signal >= 0 && (bus < 0 || at < 0 || at > r.io.now()))
        return luaL_error(L, "missing source frame");
    Guard g(r.lock);
    if (signal >= 0 && ((r.inputBus >= 0 && r.gapCount[r.inputBus] != r.eventGap) ||
                        (r.invalidThrough[bus] && at <= r.invalidThrough[bus]) ||
                        (r.signals[signal].set && at < r.signals[signal].stamp)))
        return 0;
    auto &f = r.jobs[idx].frame;
    f.len = n;
    memcpy(f.data, p, n);
    if (signal >= 0) {
        auto &s = r.signals[signal];
        s.set = true;
        s.stamp = at;
        s.bus = bus;
    }
    return 0;
}
static int createSignal(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    if (r.ns >= MaxSignals)
        return luaL_error(L, "signal limit");
    auto t = millis(L, 1);
    int idx = r.ns++;
    r.signals[idx].ttl = t;
    lua_pushinteger(L, idx);
    return 1;
}
static int valid(lua_State *L) {
    auto &r = self(L);
    int idx = number(L, 1, 0, r.ns - 1);
    bool ok;
    {
        Guard g(r.lock);
        ok = r.fresh(1ULL << idx, r.io.now());
    }
    lua_pushboolean(L, ok);
    return 1;
}
static int every(lua_State *L) {
    auto &r = self(L);
    initOnly(L);
    if (r.nt >= MaxTimers)
        return luaL_error(L, "timer limit");
    Time t = millis(L, 1);
    r.timers[r.nt++] = {ref(L, 2), r.io.now() + t, t};
    return 0;
}
static int listen(lua_State *L) {
    initOnly(L);
    auto &r = self(L);
    auto k = address(L, 1, 5);
    uint32_t id = number(L, 3, 0, 0x1fffffff);
    Key tx{id, k.bus, id > 0x7ff || bool(lua_toboolean(L, 5))};
    if (r.owns(k) || r.owns(tx) || !r.tp.add(k, tx, ref(L, 4)))
        return luaL_error(L, "invalid, full or conflicting ISO-TP link");
    for (int i = 0; i < MaxLinks; i++)
        if (r.tp.links[i].used && r.tp.links[i].rx == k) {
            lua_pushinteger(L, i);
            return 1;
        }
    return 0;
}
static int pdu(lua_State *L) {
    activeOnly(L);
    auto &r = self(L);
    int idx = number(L, 1, 0, MaxLinks - 1);
    size_t len;
    const auto *data = (const uint8_t *)luaL_checklstring(L, 2, &len);
    bool ok = false, await = lua_toboolean(L, lua_upvalueindex(1));
    if (len > 0 && len <= MaxPdu) {
        if (r.source == Source::Preview) {
            char msg[MaxPdu * 2 + 1];
            hex(data, len, msg);
            r.publish("unsent_pdu", msg);
            ok = true;
        } else {
            Guard g(r.lock);
            ok = r.io.enabled(r.tp.links[idx].tx.bus) &&
                 r.tp.send(r.tp.links[idx], data, len, r.io.now(), await);
        }
    }
    lua_pushboolean(L, ok);
    return 1;
}
static int print(lua_State *L) {
    const char *text = luaL_checkstring(L, 1);
    self(L).publish("lua", text);
    return 0;
}
static int module(lua_State *L) {
    const char *name = luaL_checkstring(L, 1);
    lua_settop(L, 1);
    lua_getfield(L, LUA_REGISTRYINDEX, "loaded");
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1))
        return 1;
    lua_pop(L, 1);
    lua_pushboolean(L, true);
    lua_setfield(L, 2, name);
    lua_getfield(L, LUA_REGISTRYINDEX, "modules");
    lua_getfield(L, -1, name);
    if (!lua_isfunction(L, -1))
        return luaL_error(L, "unknown module %s", name);
    lua_call(L, 0, 1);
    if (lua_isnil(L, -1))
        lua_pushboolean(L, true);
    lua_pushvalue(L, -1);
    lua_setfield(L, 2, name);
    return 1;
}
bool moduleName(const char *name) {
    if (!name || !*name || strlen(name) > 48)
        return false;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_'))
            return false;
    return true;
}
static int boot(lua_State *L) {
    auto files = (cJSON *)lua_touserdata(L, 1);
    const luaL_Reg libs[] = {{"_G", luaopen_base},     {"string", luaopen_string}, {"math", luaopen_math},
                             {"table", luaopen_table}, {"utf8", luaopen_utf8},     {nullptr, nullptr}};
    for (auto *lib = libs; lib->name; lib++) {
        luaL_requiref(L, lib->name, lib->func, 1);
        lua_pop(L, 1);
    }
    for (auto name : {"dofile", "loadfile", "load", "collectgarbage", "pcall", "xpcall", "setmetatable",
                      "getmetatable", "warn"}) {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }
    lua_pushcfunction(L, print);
    lua_setglobal(L, "print");
    lua_pushcfunction(L, module);
    lua_setglobal(L, "require");
    lua_pushinteger(L, 0);
    lua_setglobal(L, "CAN_A");
    lua_pushinteger(L, 1);
    lua_setglobal(L, "CAN_B");
    Emu::install(L);
    lua_newtable(L);
    lua_pushcfunction(L, registerPid);
    lua_setfield(L, -2, "pid");
    lua_setglobal(L, "obd");
    static const luaL_Reg can[] = {{"on_gap", onGap},  {"subscribe", subscribe}, {"watch", watch},
                                   {"latest", latest}, {"send", send},           {"periodic", periodic},
                                   {"update", update}, {"fallback", fallback},   {nullptr, nullptr}};
    luaL_newlib(L, can);
    lua_setglobal(L, "can");
    static const luaL_Reg sig[] = {{"create", createSignal}, {"valid", valid}, {nullptr, nullptr}};
    luaL_newlib(L, sig);
    lua_setglobal(L, "signal");
    lua_newtable(L);
    lua_pushcfunction(L, every);
    lua_setfield(L, -2, "every");
    lua_setglobal(L, "timer");
    lua_newtable(L);
    lua_pushcfunction(L, listen);
    lua_setfield(L, -2, "listen");
    for (int i = 0; i < 2; i++) {
        lua_pushboolean(L, i);
        lua_pushcclosure(L, pdu, 1);
        lua_setfield(L, -2, i ? "request" : "reply");
    }
    lua_setglobal(L, "isotp");
    lua_newtable(L);
    lua_setglobal(L, "exports");
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "loaded");
    lua_newtable(L);
    int count = 0;
    for (auto *f = files->child; f; f = f->next) {
        if (!moduleName(f->string) || !cJSON_IsString(f) || ++count > 32)
            return luaL_error(L, "invalid module");
        lua_getfield(L, -1, f->string);
        if (!lua_isnil(L, -1))
            return luaL_error(L, "duplicate module");
        lua_pop(L, 1);
        if (luaL_loadbufferx(L, f->valuestring, strlen(f->valuestring), f->string, "t") != LUA_OK)
            return lua_error(L);
        lua_setfield(L, -2, f->string);
    }
    lua_setfield(L, LUA_REGISTRYINDEX, "modules");
    if (!cJSON_GetObjectItemCaseSensitive(files, "main"))
        return luaL_error(L, "main.lua required");
    if (!lua_toboolean(L, 2)) {
        lua_getglobal(L, "require");
        lua_pushliteral(L, "main");
        lua_call(L, 1, 0);
    }
    return 0;
}
bool Runtime::load(const cJSON *files, bool syntaxOnly) {
    if (L || !cJSON_IsObject(files)) {
        fail("expected module object");
        return false;
    }
    L = lua_newstate(allocate, &mem);
    if (!L) {
        fail("Lua allocation failed");
        return false;
    }
    lua_atpanic(L, [](lua_State *s) -> int {
        fprintf(stderr, "panic %s\n", lua_tostring(s, -1));
        return 0;
    });
    *static_cast<Runtime **>(lua_getextraspace(L)) = this;
    lua_pushcfunction(L, boot);
    lua_pushlightuserdata(L, (void *)files);
    lua_pushboolean(L, syntaxOnly);
    bool ok = call(2);
    assembling = false;
    return ok;
}
struct Delivery {
    Event *e;
    Reply *r;
};
static int deliver(lua_State *L) {
    auto d = (Delivery *)lua_touserdata(L, 1);
    if (d->e) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, d->e->ref);
        pushFrame(L, d->e->frame);
        lua_call(L, 1, 0);
    } else {
        Reply &r = *d->r;
        lua_rawgeti(L, LUA_REGISTRYINDEX, r.ref);
        if (r.len)
            lua_pushlstring(L, (const char *)r.data, r.len);
        else
            lua_pushnil(L);
        if (r.error[0])
            lua_pushstring(L, r.error);
        else
            lua_pushnil(L);
        lua_call(L, 2, 0);
    }
    return 0;
}
bool Runtime::run(unsigned maxCallbacks) {
    if (failed || !L)
        return false;
    for (int b = 0; b < 2 && gapRef; b++) {
        uint32_t count;
        {
            Guard g(lock);
            count = gapCount[b];
        }
        if (count == gapSeen[b])
            continue;
        lua_rawgeti(L, LUA_REGISTRYINDEX, gapRef);
        lua_pushinteger(L, b);
        lua_pushinteger(L, count - gapSeen[b]);
        gapSeen[b] = count;
        if (!call(2))
            return false;
    }
    for (int i = 0; i < nt; i++) {
        Timer &t = timers[i];
        Time now = io.now();
        if (now < t.next)
            continue;
        t.next += ((now - t.next) / t.period + 1) * t.period;
        lua_rawgeti(L, LUA_REGISTRYINDEX, t.ref);
        if (!call(0))
            return false;
    }
    while (maxCallbacks--) {
        Event e{};
        Reply reply;
        Delivery d{};
        {
            Guard g(lock);
            if (auto *p = replies.pop()) {
                reply = *p;
                d.r = &reply;
            } else if (auto *q = events.pop()) {
                e = *q;
                d.e = &e;
                if (gapCount[e.frame.key.bus] != e.gap)
                    continue;
            } else
                break;
        }
        arrival = e.frame.at;
        inputBus = d.e ? e.frame.key.bus : -1;
        eventGap = e.gap;
        lua_pushcfunction(L, deliver);
        lua_pushlightuserdata(L, &d);
        if (!call(1))
            return false;
        inputBus = -1;
        stats.events++;
    }
    return true;
}
static int exported(lua_State *L) {
    lua_getglobal(L, "exports");
    if (!lua_istable(L, -1))
        return 0;
    lua_getfield(L, -1, (const char *)lua_touserdata(L, 1));
    if (!lua_isfunction(L, -1))
        return 0;
    lua_pushstring(L, (const char *)lua_touserdata(L, 2));
    lua_call(L, 1, 1);
    luaL_tolstring(L, -1, nullptr);
    return 1;
}
bool Runtime::invoke(const char *name, const char *arg, char *reply, size_t size) {
    if (!L || failed || !moduleName(name))
        return false;
    lua_pushcfunction(L, exported);
    lua_pushlightuserdata(L, (void *)name);
    lua_pushlightuserdata(L, (void *)arg);
    if (!call(2, 1))
        return false;
    auto str = lua_tostring(L, -1);
    if (str)
        snprintf(reply, size, "%s", str);
    lua_pop(L, 1);
    return str != nullptr;
}
} // namespace gw
