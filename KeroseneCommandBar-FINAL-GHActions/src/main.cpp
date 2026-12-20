#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "vh_compat.h"

namespace {

constexpr DWORD TOGGLE_KEY      = VK_NEXT; // Page Down
constexpr int   MAX_SUGGESTIONS = 7;
constexpr int   MAX_LOG_LINES   = 6;
constexpr int   MAX_HISTORY     = 40;

// Colors in ViceHook 0xRRGGBBAA format
constexpr uint32_t COL_BG_LOG      = 0x0B0E14D9;
constexpr uint32_t COL_BG_INPUT    = 0x11161FF2;
constexpr uint32_t COL_BG_LIST     = 0x0B0E14EC;
constexpr uint32_t COL_BG_SEL      = 0x00D49B46;
constexpr uint32_t COL_BORDER      = 0x263142CC;
constexpr uint32_t COL_ACCENT      = 0x00D49BFF;
constexpr uint32_t COL_TEXT_WHITE  = 0xF3F6FAFF;
constexpr uint32_t COL_TEXT_DIM    = 0x9AA7B8FF;
constexpr uint32_t COL_TEXT_OK     = 0x4CE6A8FF;
constexpr uint32_t COL_TEXT_ERR    = 0xFF6B6BFF;
constexpr uint32_t COL_TEXT_ECHO   = 0x7FB8FFFF;
constexpr uint32_t COL_TEXT_HINT   = 0x7E8C9FFF;

struct LogEntry {
    std::string text;
    uint32_t color;
};

struct CommandDef {
    const char* name;
    const char* usage;
    const char* desc;
    bool keep_open;
    void (*fn)(const std::vector<std::string>& args);
};

struct State {
    std::mutex mu;
    bool open = false;
    bool god_mode = false;
    bool has_saved_pos = false;
    Vector3 saved_pos{};
    float saved_heading = 0.0f;
    std::string input;
    std::deque<LogEntry> log;
    std::vector<std::string> history;
    int history_idx = -1;
    int suggestion_idx = 0;
    std::vector<std::string> pending_commands;
};

State g_state;
HMODULE g_module = nullptr;

static void get_viewport(float& w_px, float& h_px) {
    HWND fg = GetForegroundWindow();
    RECT rc{};
    if (fg && GetClientRect(fg, &rc) && (rc.right - rc.left) > 200 && (rc.bottom - rc.top) > 200) {
        w_px = static_cast<float>(rc.right - rc.left);
        h_px = static_cast<float>(rc.bottom - rc.top);
        return;
    }
    w_px = static_cast<float>(GetSystemMetrics(SM_CXSCREEN));
    h_px = static_cast<float>(GetSystemMetrics(SM_CYSCREEN));
    if (w_px < 640.0f) w_px = 1920.0f;
    if (h_px < 480.0f) h_px = 1080.0f;
}

static std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

static std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static void push_log(const std::string& text, uint32_t color = COL_TEXT_DIM) {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.log.push_back({ text, color });
    while (static_cast<int>(g_state.log.size()) > MAX_LOG_LINES) {
        g_state.log.pop_front();
    }
}

static std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quote = false;
    char quote_char = 0;

    for (char c : line) {
        if (in_quote) {
            if (c == quote_char) in_quote = false;
            else cur.push_back(c);
        } else if (c == '"' || c == '\'') {
            in_quote = true;
            quote_char = c;
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static uint64_t joaat32(const std::string& s) {
    uint32_t h = 0;
    for (unsigned char c : s) {
        h += static_cast<unsigned char>(std::tolower(c));
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return static_cast<uint64_t>(h);
}

static Hash resolve_model_key(const std::string& name) {
    if (name.rfind("0x", 0) == 0 || name.rfind("0X", 0) == 0) {
        return static_cast<Hash>(std::strtoull(name.c_str(), nullptr, 16));
    }
    return static_cast<Hash>(joaat32(name));
}

static void notify_ok(const std::string& msg) {
    push_log("[ok] " + msg, COL_TEXT_OK);
    showNotification(msg.c_str());
}

static void notify_err(const std::string& msg) {
    push_log("[!] " + msg, COL_TEXT_ERR);
}

static bool entity_valid(Entity e) {
#if HAS_DOES_ENTITY_EXIST
    return ENTITY::DOES_ENTITY_EXIST(e) != FALSE;
#else
    (void)e;
    return false;
#endif
}

static Vehicle get_current_veh(Ped& out_ped) {
#if HAS_PLAYER_PED_ID && HAS_GET_VEH_IN && HAS_DOES_ENTITY_EXIST
    out_ped = PLAYER::PLAYER_PED_ID();
    Vehicle veh = PED::GET_VEHICLE_PED_IS_IN(out_ped, FALSE);
    if (!entity_valid(veh)) {
        notify_err("Entre em um veiculo primeiro");
        return Vehicle{};
    }
    return veh;
#else
    (void)out_ped;
    notify_err("Nativa de veiculo indisponivel nesta build");
    return Vehicle{};
#endif
}

// ============================================================
// Commands (60+ fast commands with auto-close on Enter)
// ============================================================

static void cmd_help(const std::vector<std::string>&);

static void cmd_clear(const std::vector<std::string>&) {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.log.clear();
}

static void cmd_close(const std::vector<std::string>&) {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.open = false;
}

static void clear_wanted_internal(const char* label) {
#if HAS_PLAYER_ID && (HAS_CLEAR_WANTED || HAS_SET_WANTED)
    Player pid = PLAYER::PLAYER_ID();
#if HAS_CLEAR_WANTED
    PLAYER::CLEAR_PLAYER_WANTED_LEVEL(pid);
#endif
#if HAS_SET_WANTED
    PLAYER::SET_PLAYER_WANTED_LEVEL(pid, 0, FALSE);
#endif
#if HAS_SET_WANTED_NOW
    PLAYER::SET_PLAYER_WANTED_LEVEL_NOW(pid, FALSE);
#endif
    notify_ok(label);
#else
    (void)label;
    notify_err("Nativas de wanted indisponiveis nesta build");
#endif
}

static void set_wanted_lvl(int lvl) {
    lvl = std::clamp(lvl, 0, 5);
    if (lvl == 0) { clear_wanted_internal("Estrelas removidas"); return; }
#if HAS_PLAYER_ID && HAS_SET_WANTED
    Player pid = PLAYER::PLAYER_ID();
    PLAYER::SET_PLAYER_WANTED_LEVEL(pid, lvl, FALSE);
#if HAS_SET_WANTED_NOW
    PLAYER::SET_PLAYER_WANTED_LEVEL_NOW(pid, FALSE);
#endif
    notify_ok("Estrelas: " + std::to_string(lvl));
#else
    notify_err("SET_PLAYER_WANTED_LEVEL indisponivel");
#endif
}

static void cmd_nocops(const std::vector<std::string>&)  { clear_wanted_internal("Estrelas removidas"); }
static void cmd_noheat(const std::vector<std::string>&)  { clear_wanted_internal("Heat/procurado limpo"); }
static void cmd_wanted0(const std::vector<std::string>&) { set_wanted_lvl(0); }
static void cmd_wanted5(const std::vector<std::string>&) { set_wanted_lvl(5); }

static void cmd_cops(const std::vector<std::string>& args) {
    if (args.empty()) { clear_wanted_internal("Estrelas removidas"); return; }
    set_wanted_lvl(std::atoi(args[0].c_str()));
}

static void cmd_maxcops(const std::vector<std::string>& args) {
#if HAS_SET_MAX_WANTED
    int lvl = args.empty() ? 0 : std::clamp(std::atoi(args[0].c_str()), 0, 5);
    PLAYER::SET_MAX_WANTED_LEVEL(lvl);
    notify_ok("Maximo de estrelas: " + std::to_string(lvl));
#else
    (void)args;
    notify_err("SET_MAX_WANTED_LEVEL indisponivel");
#endif
}

static void cmd_spawn(const std::vector<std::string>& args) {
    if (args.empty()) { notify_err("Uso: spawn <veiculo>"); return; }
#if HAS_PLAYER_PED_ID && HAS_GET_COORDS_2 && HAS_GET_HEADING && HAS_REQUEST_MODEL && HAS_HAS_MODEL_LOADED && (HAS_CREATE_VEH_8 || HAS_CREATE_VEH_7)
    const std::string& name = args[0];
    Hash model = resolve_model_key(name);
#if HAS_IS_MODEL_VALID
    if (!STREAMING::IS_MODEL_VALID(model)) {
        notify_err("Modelo invalido: " + name + " (tente 0xKEY)");
        return;
    }
#endif
    STREAMING::REQUEST_MODEL(model);
    bool loaded = false;
    for (int i = 0; i < 60; ++i) {
        if (STREAMING::HAS_MODEL_LOADED(model)) { loaded = true; break; }
        WAIT(50);
    }
    if (!loaded) {
        notify_err("Modelo nao carregou: " + name);
        return;
    }
    Ped ped = PLAYER::PLAYER_PED_ID();
    Vector3 pos = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    float heading = ENTITY::GET_ENTITY_HEADING(ped);
    pos.x += -std::sin(heading) * 4.5f;
    pos.y +=  std::cos(heading) * 4.5f;

#if HAS_CREATE_VEH_8
    Vehicle veh = VEHICLE::CREATE_VEHICLE(model, pos.x, pos.y, pos.z, heading, TRUE, FALSE, FALSE);
#else
    Vehicle veh = VEHICLE::CREATE_VEHICLE(model, pos.x, pos.y, pos.z, heading, TRUE, FALSE);
#endif
    if (entity_valid(veh)) {
#if HAS_SET_INTO_VEH
        PED::SET_PED_INTO_VEHICLE(ped, veh, -1);
#endif
        notify_ok("Spawnado: " + name);
    } else {
        notify_err("Falha ao criar veiculo: " + name);
    }
#else
    notify_err("Nativas de spawn indisponiveis nesta build");
#endif
}

static void cmd_god(const std::vector<std::string>& args) {
#if HAS_PLAYER_PED_ID && HAS_SET_INVINCIBLE
    if (!args.empty()) {
        std::string a = to_lower(args[0]);
        g_state.god_mode = (a == "on" || a == "1" || a == "true");
    } else {
        g_state.god_mode = !g_state.god_mode;
    }
    Ped ped = PLAYER::PLAYER_PED_ID();
    ENTITY::SET_ENTITY_INVINCIBLE(ped, g_state.god_mode ? TRUE : FALSE);
    notify_ok(std::string("God mode: ") + (g_state.god_mode ? "ON" : "OFF"));
#else
    (void)args;
    notify_err("SET_ENTITY_INVINCIBLE indisponivel");
#endif
}

static void cmd_nogod(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && HAS_SET_INVINCIBLE
    g_state.god_mode = false;
    ENTITY::SET_ENTITY_INVINCIBLE(PLAYER::PLAYER_PED_ID(), FALSE);
    notify_ok("God mode: OFF");
#else
    notify_err("SET_ENTITY_INVINCIBLE indisponivel");
#endif
}

static void cmd_heal(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && (HAS_SET_HEALTH_3 || HAS_SET_HEALTH_2)
    Ped ped = PLAYER::PLAYER_PED_ID();
    int max_hp = 200;
#if HAS_GET_MAX_HEALTH
    int m = ENTITY::GET_ENTITY_MAX_HEALTH(ped);
    if (m > 0) max_hp = m;
#endif
#if HAS_SET_HEALTH_3
    ENTITY::SET_ENTITY_HEALTH(ped, max_hp, 0);
#else
    ENTITY::SET_ENTITY_HEALTH(ped, max_hp);
#endif
#if HAS_SET_ARMOUR
    PED::SET_PED_ARMOUR(ped, 100);
#endif
    notify_ok("Vida e colete cheios");
#else
    notify_err("SET_ENTITY_HEALTH indisponivel");
#endif
}

static void cmd_armor(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && HAS_SET_ARMOUR
    PED::SET_PED_ARMOUR(PLAYER::PLAYER_PED_ID(), 100);
    notify_ok("Colete cheio");
#else
    notify_err("SET_PED_ARMOUR indisponivel");
#endif
}

static void cmd_suicide(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && (HAS_SET_HEALTH_3 || HAS_SET_HEALTH_2)
    Ped ped = PLAYER::PLAYER_PED_ID();
#if HAS_SET_INVINCIBLE
    ENTITY::SET_ENTITY_INVINCIBLE(ped, FALSE);
#endif
    g_state.god_mode = false;
#if HAS_SET_HEALTH_3
    ENTITY::SET_ENTITY_HEALTH(ped, 0, 0);
#else
    ENTITY::SET_ENTITY_HEALTH(ped, 0);
#endif
    notify_ok("Respawn solicitado");
#else
    notify_err("SET_ENTITY_HEALTH indisponivel");
#endif
}

static void cmd_repair(const std::vector<std::string>&) {
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
#if HAS_SET_VEH_FIXED
    VEHICLE::SET_VEHICLE_FIXED(veh);
#endif
#if HAS_SET_VEH_GROUND
    VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY(veh);
#endif
#if HAS_SET_VEH_DIRT
    VEHICLE::SET_VEHICLE_DIRT_LEVEL(veh, 0.0f);
#endif
    notify_ok("Veiculo reparado e limpo");
}

static void cmd_wash(const std::vector<std::string>&) {
#if HAS_SET_VEH_DIRT
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    VEHICLE::SET_VEHICLE_DIRT_LEVEL(veh, 0.0f);
    notify_ok("Veiculo lavado");
#else
    notify_err("SET_VEHICLE_DIRT_LEVEL indisponivel");
#endif
}

static void cmd_dirt(const std::vector<std::string>& args) {
#if HAS_SET_VEH_DIRT
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    float lvl = args.empty() ? 15.0f : std::clamp(static_cast<float>(std::atof(args[0].c_str())), 0.0f, 15.0f);
    VEHICLE::SET_VEHICLE_DIRT_LEVEL(veh, lvl);
    notify_ok("Sujeira ajustada");
#else
    (void)args;
    notify_err("SET_VEHICLE_DIRT_LEVEL indisponivel");
#endif
}

static void cmd_flip(const std::vector<std::string>&) {
#if HAS_SET_VEH_GROUND
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    VEHICLE::SET_VEHICLE_ON_GROUND_PROPERLY(veh);
    notify_ok("Veiculo desvirado");
#else
    notify_err("SET_VEHICLE_ON_GROUND_PROPERLY indisponivel");
#endif
}

static void cmd_delveh(const std::vector<std::string>&) {
#if HAS_DELETE_VEH
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
#if HAS_SET_MISSION_ENTITY
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(veh, TRUE, TRUE);
#endif
    VEHICLE::DELETE_VEHICLE(&veh);
    notify_ok("Veiculo deletado");
#else
    notify_err("DELETE_VEHICLE indisponivel");
#endif
}

static void cmd_engine(const std::vector<std::string>& args) {
#if HAS_SET_VEH_ENGINE_4
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    bool on = args.empty() ? true : (to_lower(args[0]) != "off" && args[0] != "0");
    VEHICLE::SET_VEHICLE_ENGINE_ON(veh, on ? TRUE : FALSE, TRUE, FALSE);
    notify_ok(std::string("Motor: ") + (on ? "ON" : "OFF"));
#else
    (void)args;
    notify_err("SET_VEHICLE_ENGINE_ON indisponivel");
#endif
}

static void cmd_boost(const std::vector<std::string>& args) {
#if HAS_MOD_TOP_SPEED || HAS_CHEAT_POWER
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    float mult = args.empty() ? 25.0f : std::clamp(static_cast<float>(std::atof(args[0].c_str())), 0.0f, 200.0f);
#if HAS_MOD_TOP_SPEED
    VEHICLE::MODIFY_VEHICLE_TOP_SPEED(veh, mult);
#endif
#if HAS_CHEAT_POWER
    VEHICLE::SET_VEHICLE_CHEAT_POWER_INCREASE(veh, mult > 0.0f ? 1.8f : 1.0f);
#endif
    char buf[64];
    std::snprintf(buf, sizeof(buf), "Turbo aplicado: +%.0f", mult);
    notify_ok(buf);
#else
    (void)args;
    notify_err("Nativas de turbo indisponiveis");
#endif
}

static void cmd_lock(const std::vector<std::string>&) {
#if HAS_SET_VEH_LOCKED
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    VEHICLE::SET_VEHICLE_DOORS_LOCKED(veh, 2);
    notify_ok("Portas trancadas");
#else
    notify_err("SET_VEHICLE_DOORS_LOCKED indisponivel");
#endif
}

static void cmd_unlock(const std::vector<std::string>&) {
#if HAS_SET_VEH_LOCKED
    Ped ped;
    Vehicle veh = get_current_veh(ped);
    if (!entity_valid(veh)) return;
    VEHICLE::SET_VEHICLE_DOORS_LOCKED(veh, 1);
    notify_ok("Portas destrancadas");
#else
    notify_err("SET_VEHICLE_DOORS_LOCKED indisponivel");
#endif
}

static void set_time_val(int h, int m = 0) {
#if HAS_SET_CLOCK_TIME
    h = std::clamp(h, 0, 23);
    m = std::clamp(m, 0, 59);
    CLOCK::SET_CLOCK_TIME(h, m, 0);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "Hora: %02d:%02d", h, m);
    notify_ok(buf);
#else
    (void)h; (void)m;
    notify_err("SET_CLOCK_TIME indisponivel");
#endif
}

static void cmd_time(const std::vector<std::string>& args) {
    if (args.empty()) { notify_err("Uso: time <0-23> [0-59]"); return; }
    set_time_val(std::atoi(args[0].c_str()), args.size() > 1 ? std::atoi(args[1].c_str()) : 0);
}

static void set_speed_val(float scale) {
#if HAS_SET_TIME_SCALE
    scale = std::clamp(scale, 0.1f, 2.0f);
    MISC::SET_TIME_SCALE(scale);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "Velocidade: %.2fx", scale);
    notify_ok(buf);
#else
    (void)scale;
    notify_err("SET_TIME_SCALE indisponivel");
#endif
}

static void cmd_speed(const std::vector<std::string>& args) {
    set_speed_val(args.empty() ? 1.0f : static_cast<float>(std::atof(args[0].c_str())));
}

static void set_weather_val(const std::string& w) {
#if HAS_SET_WEATHER_1
    MISC::SET_WEATHER_TYPE(w.c_str());
    notify_ok("Clima: " + w);
#else
    (void)w;
    notify_err("SET_WEATHER_TYPE indisponivel");
#endif
}

static void cmd_weather(const std::vector<std::string>& args) {
    if (args.empty()) { notify_err("Uso: weather <clear|extrasunny|clouds|rain|thunder|foggy>"); return; }
    set_weather_val(args[0]);
}

static void cmd_coords(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && HAS_GET_COORDS_2
    Ped ped = PLAYER::PLAYER_PED_ID();
    Vector3 p = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    float h = 0.0f;
#if HAS_GET_HEADING
    h = ENTITY::GET_ENTITY_HEADING(ped);
#endif
    char buf[96];
    std::snprintf(buf, sizeof(buf), "Pos: %.2f  %.2f  %.2f  (h=%.2f rad)", p.x, p.y, p.z, h);
    push_log(buf, COL_TEXT_OK);
#else
    notify_err("GET_ENTITY_COORDS indisponivel");
#endif
}

static void cmd_savepos(const std::vector<std::string>&) {
#if HAS_PLAYER_PED_ID && HAS_GET_COORDS_2
    Ped ped = PLAYER::PLAYER_PED_ID();
    g_state.saved_pos = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
#if HAS_GET_HEADING
    g_state.saved_heading = ENTITY::GET_ENTITY_HEADING(ped);
#endif
    g_state.has_saved_pos = true;
    notify_ok("Posicao salva (use loadpos)");
#else
    notify_err("GET_ENTITY_COORDS indisponivel");
#endif
}

static void cmd_loadpos(const std::vector<std::string>&) {
    if (!g_state.has_saved_pos) { notify_err("Nenhuma posicao salva ainda"); return; }
#if HAS_PLAYER_PED_ID && HAS_SET_COORDS_8
    Ped ped = PLAYER::PLAYER_PED_ID();
    ENTITY::SET_ENTITY_COORDS(ped, g_state.saved_pos.x, g_state.saved_pos.y, g_state.saved_pos.z, FALSE, FALSE, FALSE, TRUE);
#if HAS_SET_HEADING
    ENTITY::SET_ENTITY_HEADING(ped, g_state.saved_heading);
#endif
    notify_ok("Voltou para a posicao salva");
#else
    notify_err("SET_ENTITY_COORDS indisponivel");
#endif
}

static void cmd_tp(const std::vector<std::string>& args) {
    if (args.size() < 3) { notify_err("Uso: tp <x> <y> <z>"); return; }
#if HAS_PLAYER_PED_ID && HAS_SET_COORDS_8
    float x = static_cast<float>(std::atof(args[0].c_str()));
    float y = static_cast<float>(std::atof(args[1].c_str()));
    float z = static_cast<float>(std::atof(args[2].c_str()));
    ENTITY::SET_ENTITY_COORDS(PLAYER::PLAYER_PED_ID(), x, y, z, FALSE, FALSE, FALSE, TRUE);
    notify_ok("Teleportado");
#else
    notify_err("SET_ENTITY_COORDS indisponivel");
#endif
}

static void cmd_set(const std::vector<std::string>& args) {
    if (args.empty()) { notify_err("Uso: set <time|weather|speed|god|cops> <valor>"); return; }
    std::string sub = to_lower(args[0]);
    std::vector<std::string> rest(args.begin() + 1, args.end());
    if (sub == "time")                     return cmd_time(rest);
    if (sub == "weather")                  return cmd_weather(rest);
    if (sub == "speed")                    return cmd_speed(rest);
    if (sub == "god")                      return cmd_god(rest);
    if (sub == "cops" || sub == "wanted")  return cmd_cops(rest);
    notify_err("Subcomando invalido: " + sub);
}

static void cmd_morning(const std::vector<std::string>&)  { set_time_val(7, 0); }
static void cmd_day(const std::vector<std::string>&)      { set_time_val(10, 0); }
static void cmd_noon(const std::vector<std::string>&)     { set_time_val(12, 0); }
static void cmd_sunset(const std::vector<std::string>&)   { set_time_val(18, 30); }
static void cmd_dusk(const std::vector<std::string>&)     { set_time_val(19, 30); }
static void cmd_night(const std::vector<std::string>&)    { set_time_val(23, 0); }
static void cmd_midnight(const std::vector<std::string>&) { set_time_val(0, 0); }
static void cmd_sun(const std::vector<std::string>&)      { set_weather_val("EXTRASUNNY"); }
static void cmd_cw(const std::vector<std::string>&)       { set_weather_val("CLEAR"); }
static void cmd_clouds(const std::vector<std::string>&)   { set_weather_val("CLOUDS"); }
static void cmd_overcast(const std::vector<std::string>&) { set_weather_val("OVERCAST"); }
static void cmd_rain(const std::vector<std::string>&)     { set_weather_val("RAIN"); }
static void cmd_storm(const std::vector<std::string>&)    { set_weather_val("THUNDER"); }
static void cmd_fog(const std::vector<std::string>&)      { set_weather_val("FOGGY"); }
static void cmd_smog(const std::vector<std::string>&)     { set_weather_val("SMOG"); }
static void cmd_snow(const std::vector<std::string>&)     { set_weather_val("SNOW"); }
static void cmd_uslow(const std::vector<std::string>&)    { set_speed_val(0.15f); }
static void cmd_slow(const std::vector<std::string>&)     { set_speed_val(0.4f); }
static void cmd_norm(const std::vector<std::string>&)     { set_speed_val(1.0f); }
static void cmd_fast(const std::vector<std::string>&)     { set_speed_val(1.8f); }

static const CommandDef g_commands[] = {
    { "nocops",       "nocops",              "Remove todas as estrelas",       false, cmd_nocops  },
    { "nc",           "nc",                  "Atalho rapido para nocops",      false, cmd_nocops  },
    { "noheat",       "noheat",              "Limpa heat / busca policial",    false, cmd_noheat  },
    { "nh",           "nh",                  "Atalho rapido para noheat",      false, cmd_noheat  },
    { "cops",         "cops <0-5>",          "Define estrelas de procurado",   false, cmd_cops    },
    { "stars",        "stars <0-5>",         "Atalho para cops <0-5>",         false, cmd_cops    },
    { "maxcops",      "maxcops <0-5>",       "Limita maximo de estrelas",      false, cmd_maxcops },
    { "wanted0",      "wanted0",             "Zera procurado",                 false, cmd_wanted0 },
    { "wanted5",      "wanted5",             "5 estrelas agora",               false, cmd_wanted5 },
    { "heal",         "heal",                "Vida e colete cheios",           false, cmd_heal    },
    { "hp",           "hp",                  "Atalho rapido para heal",        false, cmd_heal    },
    { "armor",        "armor",               "Enche o colete",                 false, cmd_armor   },
    { "god",          "god [on|off]",        "Alterna invencibilidade",        false, cmd_god     },
    { "g",            "g",                   "Atalho rapido para god",         false, cmd_god     },
    { "nogod",        "nogod",               "Desliga god mode",               false, cmd_nogod   },
    { "suicide",      "suicide",             "Respawn rapido",                 false, cmd_suicide },
    { "spawn",        "spawn <veiculo>",     "Spawna veiculo na sua frente",   false, cmd_spawn   },
    { "car",          "car <veiculo>",       "Atalho para spawn",              false, cmd_spawn   },
    { "v",            "v <veiculo>",         "Atalho rapido para spawn",       false, cmd_spawn   },
    { "fix",          "fix",                 "Repara, desvira e limpa carro",  false, cmd_repair  },
    { "repair",       "repair",              "Atalho para fix",                false, cmd_repair  },
    { "r",            "r",                   "Atalho rapido para fix",         false, cmd_repair  },
    { "flip",         "flip",                "Desvira o veiculo atual",        false, cmd_flip    },
    { "wash",         "wash",                "Lava o veiculo atual",           false, cmd_wash    },
    { "dirt",         "dirt <0-15>",         "Ajusta sujeira do veiculo",      false, cmd_dirt    },
    { "dv",           "dv",                  "Deleta o veiculo atual",         false, cmd_delveh  },
    { "engine",       "engine [on|off]",     "Liga/desliga o motor",           false, cmd_engine  },
    { "boost",        "boost [valor]",       "Aumenta velocidade/turbo",       false, cmd_boost   },
    { "turbo",        "turbo [valor]",       "Atalho para boost",              false, cmd_boost   },
    { "lock",         "lock",                "Tranca portas do veiculo",       false, cmd_lock    },
    { "unlock",       "unlock",              "Destranca portas do veiculo",    false, cmd_unlock  },
    { "morning",      "morning",             "07:00",                          false, cmd_morning },
    { "day",          "day",                 "10:00",                          false, cmd_day     },
    { "noon",         "noon",                "12:00",                          false, cmd_noon    },
    { "sunset",       "sunset",              "18:30 (por do sol)",             false, cmd_sunset  },
    { "dusk",         "dusk",                "19:30",                          false, cmd_dusk    },
    { "night",        "night",               "23:00",                          false, cmd_night   },
    { "midnight",     "midnight",            "00:00",                          false, cmd_midnight},
    { "time",         "time <0-23> [min]",   "Define horario exato",           false, cmd_time    },
    { "sun",          "sun",                 "Ensolarado",                     false, cmd_sun     },
    { "clearweather", "clearweather",        "Ceu limpo",                      false, cmd_cw      },
    { "clouds",       "clouds",              "Nublado",                        false, cmd_clouds  },
    { "overcast",     "overcast",            "Encoberto",                      false, cmd_overcast},
    { "rain",         "rain",                "Chuva",                          false, cmd_rain    },
    { "storm",        "storm",               "Tempestade",                     false, cmd_storm   },
    { "fog",          "fog",                 "Neblina",                        false, cmd_fog     },
    { "smog",         "smog",                "Smog",                           false, cmd_smog    },
    { "snow",         "snow",                "Neve",                           false, cmd_snow    },
    { "weather",      "weather <tipo>",      "Define clima por nome",          false, cmd_weather },
    { "ultraslow",    "ultraslow",           "Camera bem lenta (0.15x)",       false, cmd_uslow   },
    { "slow",         "slow",                "Camera lenta (0.4x)",            false, cmd_slow    },
    { "norm",         "norm",                "Velocidade normal (1.0x)",       false, cmd_norm    },
    { "fast",         "fast",                "Velocidade rapida (1.8x)",       false, cmd_fast    },
    { "speed",        "speed <0.1..2.0>",    "Define escala de tempo",         false, cmd_speed   },
    { "coords",       "coords",              "Mostra coordenadas atuais",      true,  cmd_coords  },
    { "pos",          "pos",                 "Atalho para coords",             true,  cmd_coords  },
    { "savepos",      "savepos",             "Salva posicao atual na memoria", false, cmd_savepos },
    { "loadpos",      "loadpos",             "Volta para posicao salva",       false, cmd_loadpos },
    { "tp",           "tp <x> <y> <z>",      "Teleporta para coordenadas",     false, cmd_tp      },
    { "set",          "set <chave> <valor>", "time, weather, speed, god, cops",false, cmd_set     },
    { "help",         "help",                "Lista grupos de comandos",       true,  cmd_help    },
    { "cmds",         "cmds",                "Atalho para help",               true,  cmd_help    },
    { "clear",        "clear",               "Limpa historico",                true,  cmd_clear   },
    { "cls",          "cls",                 "Atalho para clear",              true,  cmd_clear   },
    { "exit",         "exit",                "Fecha a barra",                  false, cmd_close   },
};

static void cmd_help(const std::vector<std::string>&) {
    push_log("Policia: nocops/nc  noheat/nh  cops <0-5>  maxcops  wanted0/5", COL_TEXT_HINT);
    push_log("Player:  heal/hp  armor  god/g  nogod  suicide", COL_TEXT_HINT);
    push_log("Carros:  spawn/car/v  fix/r  flip  wash  dirt  dv  engine  boost", COL_TEXT_HINT);
    push_log("Mundo:   morning  day  noon  sunset  night  sun  rain  storm  fog", COL_TEXT_HINT);
    push_log("Tempo:   ultraslow  slow  norm  fast  speed  |  Pos: coords savepos loadpos tp", COL_TEXT_HINT);
}

static std::vector<const CommandDef*> filter_suggestions(const std::string& input) {
    std::vector<const CommandDef*> matches;
    std::string q = to_lower(trim(input));
    size_t sp = q.find(' ');
    std::string head = (sp == std::string::npos) ? q : q.substr(0, sp);

    for (const auto& cmd : g_commands) {
        if (head.empty() || std::string(cmd.name).rfind(head, 0) == 0) {
            matches.push_back(&cmd);
        }
    }
    if (matches.empty() && !head.empty()) {
        for (const auto& cmd : g_commands) {
            if (std::string(cmd.name).find(head) != std::string::npos ||
                to_lower(cmd.desc).find(head) != std::string::npos) {
                matches.push_back(&cmd);
            }
        }
    }
    if (static_cast<int>(matches.size()) > MAX_SUGGESTIONS) {
        matches.resize(MAX_SUGGESTIONS);
    }
    return matches;
}

static void execute_command_line(const std::string& raw_line) {
    std::string line = trim(raw_line);
    if (line.empty()) return;

    push_log("> " + line, COL_TEXT_ECHO);
    auto toks = tokenize(line);
    if (toks.empty()) return;

    std::string cmd_name = to_lower(toks[0]);
    std::vector<std::string> args(toks.begin() + 1, toks.end());

    for (const auto& cmd : g_commands) {
        if (cmd_name == cmd.name) {
            cmd.fn(args);
            if (!cmd.keep_open) {
                std::lock_guard<std::mutex> lk(g_state.mu);
                g_state.open = false;
            }
            return;
        }
    }
    notify_err("Comando desconhecido: " + cmd_name + " (use help)");
}

static char vk_to_char(DWORD vk, BOOL isWithAlt) {
    if (isWithAlt) return 0;
    BYTE kb[256] = {};
    if (!GetKeyboardState(kb)) return 0;
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    wchar_t wbuf[4] = {};
    int r = ToUnicode(vk, sc, kb, wbuf, 4, 0);
    if (r == 1 && wbuf[0] >= 32 && wbuf[0] < 127) {
        return static_cast<char>(wbuf[0]);
    }
    return 0;
}

static void on_keyboard(DWORD key, WORD, BYTE, BOOL, BOOL isWithAlt, BOOL, BOOL isUpNow) {
    if (isUpNow) return;

    std::lock_guard<std::mutex> lk(g_state.mu);

    if (key == TOGGLE_KEY) {
        g_state.open = !g_state.open;
        g_state.history_idx = -1;
        g_state.suggestion_idx = 0;
        return;
    }

    if (!g_state.open) return;

    if (key == VK_ESCAPE) {
        g_state.open = false;
        return;
    }

    if (key == VK_BACK) {
        if (!g_state.input.empty()) g_state.input.pop_back();
        g_state.suggestion_idx = 0;
        return;
    }

    if (key == VK_TAB) {
        auto sug = filter_suggestions(g_state.input);
        if (!sug.empty()) {
            int idx = std::clamp(g_state.suggestion_idx, 0, static_cast<int>(sug.size()) - 1);
            g_state.input = std::string(sug[idx]->name) + " ";
        }
        return;
    }

    if (key == VK_UP) {
        auto sug = filter_suggestions(g_state.input);
        if (!g_state.input.empty() && !sug.empty()) {
            g_state.suggestion_idx = (g_state.suggestion_idx - 1 + static_cast<int>(sug.size())) % static_cast<int>(sug.size());
        } else if (!g_state.history.empty()) {
            if (g_state.history_idx < 0) g_state.history_idx = static_cast<int>(g_state.history.size()) - 1;
            else if (g_state.history_idx > 0) --g_state.history_idx;
            g_state.input = g_state.history[g_state.history_idx];
        }
        return;
    }

    if (key == VK_DOWN) {
        auto sug = filter_suggestions(g_state.input);
        if (!g_state.input.empty() && !sug.empty()) {
            g_state.suggestion_idx = (g_state.suggestion_idx + 1) % static_cast<int>(sug.size());
        } else if (!g_state.history.empty() && g_state.history_idx >= 0) {
            ++g_state.history_idx;
            if (g_state.history_idx >= static_cast<int>(g_state.history.size())) {
                g_state.history_idx = -1;
                g_state.input.clear();
            } else {
                g_state.input = g_state.history[g_state.history_idx];
            }
        }
        return;
    }

    if (key == VK_RETURN) {
        std::string line = trim(g_state.input);
        if (!line.empty()) {
            g_state.pending_commands.push_back(line);
            g_state.history.push_back(line);
            if (static_cast<int>(g_state.history.size()) > MAX_HISTORY) {
                g_state.history.erase(g_state.history.begin());
            }
        }
        g_state.input.clear();
        g_state.history_idx = -1;
        g_state.suggestion_idx = 0;
        return;
    }

    char ch = vk_to_char(key, isWithAlt);
    if (ch && g_state.input.size() < 96) {
        g_state.input.push_back(ch);
        g_state.suggestion_idx = 0;
    }
}

static void draw_chat() {
    bool is_open = false;
    std::string input;
    std::deque<LogEntry> log;
    int sug_idx = 0;

    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        is_open = g_state.open;
        input   = g_state.input;
        log     = g_state.log;
        sug_idx = g_state.suggestion_idx;
    }

    if (!is_open) return;

    blockGameInput(VH_BLOCK_KEYBOARD);

    auto suggestions = filter_suggestions(input);

    float vw = 1920.0f, vh = 1080.0f;
    get_viewport(vw, vh);

    const float target_w_px = std::clamp(vw * 0.30f, 440.0f, 680.0f);
    const float w           = target_w_px / vw;
    const float x           = 0.022f;

    const float txt_input = 0.020f;
    const float txt_row   = 0.0155f;
    const float txt_hint  = 0.0125f;

    const float row_h     = 0.026f;
    const float input_h   = 0.044f;
    const float header_h  = 0.024f;
    const float pad_x     = 12.0f / vw;
    const float border_x  = 1.0f / vw;
    const float border_y  = 1.0f / vh;
    const float gap       = 0.006f;

    const float max_drop_h = static_cast<float>(MAX_SUGGESTIONS) * row_h + 0.010f;
    const float input_y    = 1.0f - max_drop_h - input_h - 0.036f;

    if (!log.empty()) {
        float lh = static_cast<float>(log.size()) * (row_h * 0.90f) + 0.012f;
        float ly = input_y - header_h - lh - gap;
        drawRect(x - border_x, ly - border_y, w + 2.0f * border_x, lh + 2.0f * border_y, COL_BORDER);
        drawRect(x, ly, w, lh, COL_BG_LOG);
        for (size_t i = 0; i < log.size(); ++i) {
            float ry = ly + 0.006f + static_cast<float>(i) * (row_h * 0.90f);
            drawText(log[i].text.c_str(), x + pad_x, ry, txt_row * 0.92f, log[i].color, 0);
        }
    }

    float hy = input_y - header_h;
    drawRect(x - border_x, hy - border_y, w + 2.0f * border_x, header_h + input_h + 2.0f * border_y, COL_BORDER);
    drawRect(x, hy, w, header_h, 0x0D1219F2);
    drawText("COMMAND BAR", x + pad_x, hy + 0.0055f, txt_hint, COL_ACCENT, 0);
    drawText("PgDn  Tab  Enter  Esc", x + w - pad_x, hy + 0.0055f, txt_hint, COL_TEXT_HINT, 2);

    drawRect(x, input_y, w, input_h, COL_BG_INPUT);
    drawRect(x, hy, 3.0f / vw, header_h + input_h, COL_ACCENT);

    bool blink_on = ((GetTickCount64() / 500) % 2) == 0;
    std::string prompt = "> " + input + (blink_on ? "|" : "");
    drawText(prompt.c_str(), x + pad_x, input_y + 0.011f, txt_input, COL_TEXT_WHITE, 0);

    if (!suggestions.empty()) {
        float sy = input_y + input_h + gap;
        float sh = static_cast<float>(suggestions.size()) * row_h + 0.010f;
        drawRect(x - border_x, sy - border_y, w + 2.0f * border_x, sh + 2.0f * border_y, COL_BORDER);
        drawRect(x, sy, w, sh, COL_BG_LIST);
        for (size_t i = 0; i < suggestions.size(); ++i) {
            float ry = sy + 0.005f + static_cast<float>(i) * row_h;
            bool selected = (static_cast<int>(i) == sug_idx);
            if (selected) {
                drawRect(x + 4.0f / vw, ry - 0.002f, w - 8.0f / vw, row_h, COL_BG_SEL);
                drawRect(x + 4.0f / vw, ry - 0.002f, 2.0f / vw, row_h, COL_ACCENT);
            }
            drawText(suggestions[i]->usage, x + pad_x, ry + 0.003f, txt_row,
                     selected ? COL_TEXT_WHITE : 0xDDE5F0FF, 0);
            drawText(suggestions[i]->desc, x + w - pad_x, ry + 0.0045f, txt_hint,
                     selected ? 0xCFFFEAFF : COL_TEXT_HINT, 2);
        }
    }
}

static void script_main() {
    while (true) {
        std::vector<std::string> todo;
        {
            std::lock_guard<std::mutex> lk(g_state.mu);
            todo.swap(g_state.pending_commands);
        }
        for (const auto& cmd : todo) {
            execute_command_line(cmd);
        }

        draw_chat();
        WAIT(0);
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        DisableThreadLibraryCalls(hModule);
        scriptRegister(hModule, script_main);
        keyboardHandlerRegister(on_keyboard);
    } else if (reason == DLL_PROCESS_DETACH) {
        keyboardHandlerUnregister(on_keyboard);
        scriptUnregister(hModule);
    }
    return TRUE;
}
