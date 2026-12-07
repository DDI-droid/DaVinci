#include <chrono>
#include <cstdio>
extern "C" {
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
}

struct Position { float x = 0.f, y = 0.f; };
static Position g_pos;

static int l_get_x(lua_State* L) { lua_pushnumber(L, g_pos.x); return 1; }
static int l_set_x(lua_State* L) { g_pos.x = (float)luaL_checknumber(L, 1); return 0; }
static int l_get_y(lua_State* L) { lua_pushnumber(L, g_pos.y); return 1; }
static int l_set_y(lua_State* L) { g_pos.y = (float)luaL_checknumber(L, 1); return 0; }

using Clock = std::chrono::steady_clock;
static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int main() {
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    lua_register(L, "get_x", l_get_x);
    lua_register(L, "set_x", l_set_x);
    lua_register(L, "get_y", l_get_y);
    lua_register(L, "set_y", l_set_y);

    const char* script = "set_x(get_x() + 1.0); set_y(get_y() + 5.0)";

    // --- (a) cold load+run latency, as if the agent just regenerated this script ---
    const int COLD_ITERS = 500;
    const int WARMUP = 10;
    for (int i = 0; i < WARMUP; i++) {
        luaL_dostring(L, script);
    }
    double total = 0;
    double worst = 0;
    for (int i = 0; i < COLD_ITERS; i++) {
        auto t0 = Clock::now();
        if (luaL_loadstring(L, script) != LUA_OK) { fprintf(stderr, "load failed\n"); return 1; }
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) { fprintf(stderr, "pcall failed: %s\n", lua_tostring(L, -1)); return 1; }
        auto t1 = Clock::now();
        double d = ms(t0, t1);
        total += d;
        if (d > worst) worst = d;
    }
    printf("cold loadstring+pcall: avg %.5f ms, worst %.5f ms, over %d iters\n",
           total / COLD_ITERS, worst, COLD_ITERS);
    printf("after cold-load loop: x=%.1f y=%.1f\n", g_pos.x, g_pos.y);

    // --- (b) steady-state bound-C-function call overhead from Lua, tight loop ---
    g_pos = Position{};
    luaL_loadstring(L, "for i=1,100000 do set_x(get_x()+1.0) end");
    auto s0 = Clock::now();
    lua_pcall(L, 0, 0, 0);
    auto s1 = Clock::now();
    printf("100000 bound-call round trips (get_x+set_x = 2 calls each): %.3f ms total, %.2f ns/call\n",
           ms(s0, s1), ms(s0, s1) * 1e6 / (100000 * 2));
    printf("after tight loop: x=%.1f\n", g_pos.x);

    lua_close(L);
    return 0;
}
