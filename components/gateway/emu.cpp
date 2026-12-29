#include "gateway.hpp"
#include <string_view>

namespace gw {
// Called under the same runtime lock as the raw CAN watches. Decode only the
// arriving page, without allocating or calling Lua from the receive task.
void Emu::receive(const Frame &f) {
    unsigned id = f.key.id - base;
    if (f.key.bus != bus || id >= 8 || f.key.ext || f.rtr || f.len != 8)
        return;
    auto &page = pages[id];
    if (f.at < page.at)
        return;
    auto d = f.data;
    auto word = [d](int i) { return d[i] | (d[i + 1] << 8); };
    switch (id) {
    case 0:
        page = {f.at, {word(0), d[2], int8_t(d[3]), word(4), word(6)}};
        break;
    case 1:
        page = {f.at, {word(0), word(2), word(4), word(6)}};
        break;
    case 2:
        page = {f.at, {word(0), d[2], d[3], d[4], d[5], int16_t(word(6))}};
        break;
    case 3:
        page = {f.at, {int8_t(d[0]), d[1], d[2], d[3], word(4), word(6)}};
        break;
    case 4:
        page = {f.at, {d[0], int8_t(d[1]), word(2), word(4), d[6], d[7]}};
        break;
    case 5:
        page = {f.at, {d[0], d[1], int16_t(word(2)), word(4), d[6], d[7]}};
        break;
    case 6:
        page = {f.at, {word(0), word(2), d[4], d[5], d[6], d[7]}};
        break;
    case 7:
        // ECUMaster's published DBC and the Black manuals disagree on bytes 2..4.
        page = {f.at,
                {word(0), d[dbc ? 4 : 2], dbc ? int(d[2]) : (d[3] & 15), d[dbc ? 3 : 4], d[5], word(6)}};
        break;
    }
}

namespace {
struct Field {
    const char *name;
    uint8_t page, slot;
    int16_t divisor = 1, multiplier = 1;
    int8_t bit = -1;
};
constexpr Field fields[] = {
    {"rpm", 0, 0},
    {"iat", 0, 2},
    {"map", 0, 3},
    {"inj_pw", 0, 4, 62},
    {"ain1", 1, 0, 1024, 5},
    {"ain2", 1, 1, 1024, 5},
    {"ain3", 1, 2, 1024, 5},
    {"ain4", 1, 3, 1024, 5},
    {"speed", 2, 0},
    {"baro", 2, 1},
    {"oil_temp", 2, 2},
    {"oil_pressure", 2, 3, 16},
    {"fuel_pressure", 2, 4, 16},
    {"clt", 2, 5},
    {"ign_angle", 3, 0, 2},
    {"dwell", 3, 1, 20},
    {"lambda", 3, 2, 128},
    {"lambda_corr", 3, 3, 2},
    {"egt1", 3, 4},
    {"egt2", 3, 5},
    {"gear", 4, 0},
    {"ecu_temp", 4, 1},
    {"battery", 4, 2, 1000, 27},
    {"errors", 4, 3},
    {"flags", 4, 4},
    {"ethanol", 4, 5},
    {"dbw_pos", 5, 0, 2},
    {"dbw_target", 5, 1, 2},
    {"tc_drpm_raw", 5, 2},
    {"tc_drpm", 5, 3},
    {"tc_reduction", 5, 4},
    {"pit_reduction", 5, 5},
    {"ain5", 6, 0, 1024, 5},
    {"ain6", 6, 1, 1024, 5},
    {"outflags1", 6, 2},
    {"outflags2", 6, 3},
    {"outflags3", 6, 4},
    {"outflags4", 6, 5},
    {"boost_target", 7, 0},
    {"pwm1", 7, 1},
    {"gearbox_mode", 7, 2},
    {"pwm2", 7, 4},
    {"fuel_used", 7, 5, 100},
    {"err_clt", 4, 3, 1, 1, 0},
    {"err_iat", 4, 3, 1, 1, 1},
    {"err_map", 4, 3, 1, 1, 2},
    {"err_wbo", 4, 3, 1, 1, 3},
    {"err_egt1", 4, 3, 1, 1, 4},
    {"err_egt2", 4, 3, 1, 1, 5},
    {"err_alarm", 4, 3, 1, 1, 6},
    {"knocking", 4, 3, 1, 1, 7},
    {"err_flex", 4, 3, 1, 1, 8},
    {"err_dbw", 4, 3, 1, 1, 9},
    {"err_fpr", 4, 3, 1, 1, 10},
    {"gearcut", 4, 4, 1, 1, 0},
    {"als", 4, 4, 1, 1, 1},
    {"launch", 4, 4, 1, 1, 2},
    {"idle", 4, 4, 1, 1, 3},
    {"table2", 4, 4, 1, 1, 4},
    {"tc_active", 4, 4, 1, 1, 5},
    {"pit_limiter", 4, 4, 1, 1, 6},
    {"fuel_pump", 6, 5, 1, 1, 0},
    {"coolant_fan", 6, 5, 1, 1, 1},
    {"ac_clutch", 6, 5, 1, 1, 2},
    {"ac_fan", 6, 5, 1, 1, 3},
    {"nitrous", 6, 5, 1, 1, 4},
    {"starter_req", 6, 5, 1, 1, 5},
    {"boost_map", 6, 5, 1, 1, 6},
};
constexpr Field pedal{"pps", 0, 1, 2}, throttle{"tps", 5, 0, 2}, legacyThrottle{"tps", 0, 1, 2};
constexpr Field target{"lambda_target", 7, 3, 100}, dbcTarget{"lambda_target", 7, 3, 128};
constexpr Field brake{"brake_switch", 4, 4, 1, 1, 7}, cruise{"cruise_active", 6, 5, 1, 1, 7};
constexpr int MaxRead = 16;

Runtime &runtime(lua_State *L) {
    return **static_cast<Runtime **>(lua_getextraspace(L));
}
int configure(lua_State *L) {
    auto &r = runtime(L);
    auto &e = r.emu;
    if (!r.assembling || e.ttl)
        return luaL_error(L, "configure EMU once at initialization");
    static const char *const versions[] = {"v2", "v3", nullptr};
    static const char *const layouts[] = {"manual", "dbc", nullptr};
    auto bus = luaL_checkinteger(L, 1);
    auto version = luaL_checkoption(L, 2, nullptr, versions);
    auto base = luaL_optinteger(L, 3, 0x600);
    auto ttl = luaL_optinteger(L, 4, 250);
    auto layout = luaL_checkoption(L, 5, "manual", layouts);
    luaL_argcheck(L, bus == 0 || bus == 1, 1, "invalid CAN bus");
    luaL_argcheck(L, base >= 0 && base <= 0x7f8, 3, "eight standard IDs required");
    luaL_argcheck(L, ttl > 0 && ttl <= 86400000, 4, "invalid EMU timeout");
    e.bus = bus;
    e.v3 = version == 1;
    e.base = base;
    e.ttl = Time(ttl) * 1000;
    e.dbc = layout == 1;
    return 0;
}
const Field *lookup(lua_State *L, int arg) {
    auto &e = runtime(L).emu;
    if (!e.ttl)
        luaL_error(L, "call emu.configure first");
    size_t n;
    auto s = luaL_checklstring(L, arg, &n);
    std::string_view name(s, n);
    if (name == "tps")
        return e.v3 ? &throttle : &legacyThrottle;
    if (e.v3 && name == "pps")
        return &pedal;
    if (name == "lambda_target")
        return e.dbc ? &dbcTarget : &target;
    if (e.dbc && name == "brake_switch")
        return &brake;
    if (e.dbc && name == "cruise_active")
        return &cruise;
    for (auto &f : fields)
        if (name == f.name)
            return &f;
    luaL_argerror(L, arg, "unknown EMU channel for this profile");
    return nullptr;
}
int readValues(lua_State *L, const Field *const *keys, int count, bool source) {
    auto &r = runtime(L);
    auto &e = r.emu;
    int32_t raw[MaxRead];
    unsigned valid = 0;
    Time stamp;
    {
        std::lock_guard<std::recursive_mutex> guard(r.lock);
        Time now = r.io.now();
        stamp = e.pages[keys[0]->page].at;
        for (int i = 0; i < count; ++i) {
            auto &key = *keys[i];
            auto &p = e.pages[key.page];
            if (p.at >= 0 && now >= p.at && now - p.at < e.ttl) {
                raw[i] = p.raw[key.slot];
                valid |= 1U << i;
            }
        }
    }
    // Lua allocation failures can longjmp. Push results only after unlocking.
    for (int i = 0; i < count; ++i) {
        auto &key = *keys[i];
        if (!(valid & (1U << i)))
            lua_pushnil(L);
        else if (key.bit >= 0)
            lua_pushboolean(L, raw[i] & (1 << key.bit));
        else if (key.divisor == 1)
            lua_pushinteger(L, raw[i]);
        else
            lua_pushnumber(L, lua_Number(raw[i] * key.multiplier) / key.divisor);
    }
    if (!source)
        return count;
    if (!valid)
        lua_pushnil(L);
    else {
        lua_createtable(L, 0, 3);
        lua_pushinteger(L, e.bus);
        lua_setfield(L, -2, "bus");
        lua_pushinteger(L, e.base + keys[0]->page);
        lua_setfield(L, -2, "id");
        lua_pushinteger(L, stamp);
        lua_setfield(L, -2, "us");
    }
    return 2;
}
struct Binding {
    int count;
    const Field *keys[MaxRead];
};
int bound(lua_State *L) {
    auto b = static_cast<const Binding *>(lua_touserdata(L, lua_upvalueindex(1)));
    return readValues(L, b->keys, b->count, false);
}
int bind(lua_State *L) {
    int n = lua_gettop(L);
    if (n < 1 || n > MaxRead)
        return luaL_error(L, "bind 1 to 16 EMU channels");
    auto b = static_cast<Binding *>(lua_newuserdatauv(L, sizeof(Binding), 0));
    b->count = n;
    for (int i = 0; i < n; ++i)
        b->keys[i] = lookup(L, i + 1);
    lua_pushcclosure(L, bound, 1);
    return 1;
}
int read(lua_State *L) {
    auto f = lookup(L, 1);
    return readValues(L, &f, 1, false);
}
int sample(lua_State *L) {
    auto f = lookup(L, 1);
    return readValues(L, &f, 1, true);
}
} // namespace
void Emu::install(lua_State *L) {
    static const luaL_Reg api[] = {
        {"configure", configure}, {"read", read}, {"bind", bind}, {"sample", sample}, {nullptr, nullptr}};
    luaL_newlib(L, api);
    lua_setglobal(L, "emu");
}
} // namespace gw
