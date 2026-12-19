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
#include <type_traits>
#include <vector>

#include "vh_hashes_gen.h"

namespace {

// ============================================================
// Dynamic ViceHook.dll API binding (no ViceHook.lib needed!)
// ============================================================

typedef void (*KeyboardHandler)(
    DWORD key,
    WORD repeats,
    BYTE scanCode,
    BOOL isExtended,
    BOOL isWithAlt,
    BOOL wasDownBefore,
    BOOL isUpNow
);

struct ViceHookApi {
    void     (*scriptRegister)(HMODULE, void (*)())       = nullptr;
    void     (*scriptUnregister)(HMODULE)                 = nullptr;
    void     (*scriptWait)(DWORD)                         = nullptr;
    void     (*keyboardHandlerRegister)(KeyboardHandler)  = nullptr;
    void     (*keyboardHandlerUnregister)(KeyboardHandler)= nullptr;
    void     (*nativeInit)(uint64_t)                      = nullptr;
    void     (*nativePush64)(uint64_t)                    = nullptr;
    uint64_t*(*nativeCall)()                              = nullptr;
    BOOL     (*nativeExists)(uint64_t)                    = nullptr;
    void     (*drawRect)(float, float, float, float, int, int, int, int) = nullptr;
    void     (*drawText)(const char*, float, float, float, int, int, int, int) = nullptr;

    bool load() {
        HMODULE h = GetModuleHandleA("ViceHook.dll");
        if (!h) return false;
        auto sym = [h](const char* n) -> FARPROC { return GetProcAddress(h, n); };
        scriptRegister            = reinterpret_cast<decltype(scriptRegister)>(sym("scriptRegister"));
        scriptUnregister          = reinterpret_cast<decltype(scriptUnregister)>(sym("scriptUnregister"));
        scriptWait                = reinterpret_cast<decltype(scriptWait)>(sym("scriptWait"));
        keyboardHandlerRegister   = reinterpret_cast<decltype(keyboardHandlerRegister)>(sym("keyboardHandlerRegister"));
        keyboardHandlerUnregister = reinterpret_cast<decltype(keyboardHandlerUnregister)>(sym("keyboardHandlerUnregister"));
        nativeInit                = reinterpret_cast<decltype(nativeInit)>(sym("nativeInit"));
        nativePush64              = reinterpret_cast<decltype(nativePush64)>(sym("nativePush64"));
        nativeCall                = reinterpret_cast<decltype(nativeCall)>(sym("nativeCall"));
        nativeExists              = reinterpret_cast<decltype(nativeExists)>(sym("nativeExists"));
        drawRect                  = reinterpret_cast<decltype(drawRect)>(sym("drawRect"));
        drawText                  = reinterpret_cast<decltype(drawText)>(sym("drawText"));
        return scriptRegister && scriptUnregister && scriptWait &&
               keyboardHandlerRegister && keyboardHandlerUnregister &&
               nativeInit && nativePush64 && nativeCall &&
               drawRect && drawText;
    }
};

ViceHookApi g_vh;

template <typename T>
static inline uint64_t vh_pack(T v) {
    uint64_t out = 0;
    *reinterpret_cast<T*>(&out) = v;
    return out;
}

template <typename R, typename... Args>
static inline R vh_invoke(uint64_t hash, Args... args) {
    g_vh.nativeInit(hash);
    (g_vh.nativePush64(vh_pack(args)), ...);
    uint64_t* ret = g_vh.nativeCall();
    if constexpr (!std::is_void_v<R>) {
        return ret ? *reinterpret_cast<R*>(ret) : R{};
    }
}

// ============================================================
// State & Command Registry
// ============================================================

constexpr DWORD TOGGLE_KEY      = VK_NEXT; // Page Down
constexpr int   MAX_SUGGESTIONS = 6;
constexpr int   MAX_LOG_LINES   = 7;
constexpr int   MAX_HISTORY     = 32;

struct CommandDef {
    const char* name;
    const char* usage;
    const char* desc;
    void (*fn)(const std::vector<std::string>& args);
};

struct Vec3 {
    float x, y, z;
};

struct State {
    std::mutex mu;
    bool open = false;
    bool god_mode = false;
    std::string input;
    std::deque<std::string> log;
    std::vector<std::string> history;
    int history_idx = -1;
    int suggestion_idx = 0;
    std::vector<std::string> pending_commands;
};

State g_state;
HMODULE g_module = nullptr;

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

static void push_log(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.log.push_back(line);
    while (static_cast<int>(g_state.log.size()) > MAX_LOG_LINES) {
        g_state.log.pop_front();
    }
}

static bool has_native(uint64_t hash, const char* label) {
    if (hash == 0) {
        push_log(std::string("[!] Hash nao encontrado na build: ") + label);
        return false;
    }
    if (g_vh.nativeExists && !g_vh.nativeExists(hash)) {
        push_log(std::string("[!] Native indisponivel: ") + label);
        return false;
    }
    return true;
}

static std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quote = false;
    char quote_char = 0;

    for (char c : line) {
        if (in_quote) {
            if (c == quote_char) {
                in_quote = false;
            } else {
                cur.push_back(c);
            }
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

static uint64_t joaat64(const std::string& s) {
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

// ============================================================
// Commands
// ============================================================

static void cmd_help(const std::vector<std::string>&);

static void cmd_clear(const std::vector<std::string>&) {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.log.clear();
}

static void cmd_spawn(const std::vector<std::string>& args) {
    if (args.empty()) {
        push_log("[!] Uso: spawn <nome_do_veiculo>");
        return;
    }
    const std::string& model_name = args[0];
    if (!has_native(vh_hash::REQUEST_MODEL, "REQUEST_MODEL") ||
        !has_native(vh_hash::HAS_MODEL_LOADED, "HAS_MODEL_LOADED") ||
        !has_native(vh_hash::CREATE_VEHICLE, "CREATE_VEHICLE") ||
        !has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") ||
        !has_native(vh_hash::GET_ENTITY_COORDS, "GET_ENTITY_COORDS") ||
        !has_native(vh_hash::GET_ENTITY_HEADING, "GET_ENTITY_HEADING")) {
        return;
    }

    uint64_t model = (model_name.rfind("0x", 0) == 0 || model_name.rfind("0X", 0) == 0)
        ? std::strtoull(model_name.c_str(), nullptr, 16)
        : joaat64(model_name);

    vh_invoke<void>(vh_hash::REQUEST_MODEL, model);
    bool loaded = false;
    for (int i = 0; i < 60; ++i) {
        if (vh_invoke<BOOL>(vh_hash::HAS_MODEL_LOADED, model)) {
            loaded = true;
            break;
        }
        g_vh.scriptWait(50);
    }
    if (!loaded) {
        push_log("[!] Modelo nao carregou: " + model_name);
        return;
    }

    uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
    Vec3 pos = vh_invoke<Vec3>(vh_hash::GET_ENTITY_COORDS, ped, TRUE);
    float heading = vh_invoke<float>(vh_hash::GET_ENTITY_HEADING, ped);
    float rad = heading * 3.14159265f / 180.0f;
    pos.x += -std::sin(rad) * 4.5f;
    pos.y +=  std::cos(rad) * 4.5f;

    uint64_t veh = vh_invoke<uint64_t>(vh_hash::CREATE_VEHICLE, model, pos.x, pos.y, pos.z, heading, TRUE, FALSE, FALSE);
    if (veh && vh_hash::SET_PED_INTO_VEHICLE && (!g_vh.nativeExists || g_vh.nativeExists(vh_hash::SET_PED_INTO_VEHICLE))) {
        vh_invoke<void>(vh_hash::SET_PED_INTO_VEHICLE, ped, veh, -1);
    }
    push_log("[ok] Veiculo spawnado: " + model_name);
}

static void cmd_god(const std::vector<std::string>& args) {
    if (!args.empty()) {
        std::string a = to_lower(args[0]);
        g_state.god_mode = (a == "on" || a == "1" || a == "true");
    } else {
        g_state.god_mode = !g_state.god_mode;
    }
    if (has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") &&
        has_native(vh_hash::SET_ENTITY_INVINCIBLE, "SET_ENTITY_INVINCIBLE")) {
        uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
        vh_invoke<void>(vh_hash::SET_ENTITY_INVINCIBLE, ped, g_state.god_mode ? TRUE : FALSE);
    }
    push_log(std::string("[ok] God mode: ") + (g_state.god_mode ? "ON" : "OFF"));
}

static void cmd_heal(const std::vector<std::string>&) {
    if (!has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") ||
        !has_native(vh_hash::SET_ENTITY_HEALTH, "SET_ENTITY_HEALTH")) {
        return;
    }
    uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
    vh_invoke<void>(vh_hash::SET_ENTITY_HEALTH, ped, 200, 0);
    if (vh_hash::SET_PED_ARMOUR && (!g_vh.nativeExists || g_vh.nativeExists(vh_hash::SET_PED_ARMOUR))) {
        vh_invoke<void>(vh_hash::SET_PED_ARMOUR, ped, 100);
    }
    push_log("[ok] Vida e colete restaurados");
}

static void cmd_repair(const std::vector<std::string>&) {
    if (!has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") ||
        !has_native(vh_hash::GET_VEHICLE_PED_IS_IN, "GET_VEHICLE_PED_IS_IN") ||
        !has_native(vh_hash::SET_VEHICLE_FIXED, "SET_VEHICLE_FIXED")) {
        return;
    }
    uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
    uint64_t veh = vh_invoke<uint64_t>(vh_hash::GET_VEHICLE_PED_IS_IN, ped, FALSE);
    if (!veh) {
        push_log("[!] Entre em um veiculo primeiro");
        return;
    }
    vh_invoke<void>(vh_hash::SET_VEHICLE_FIXED, veh);
    if (vh_hash::SET_VEHICLE_ON_GROUND_PROPERLY && (!g_vh.nativeExists || g_vh.nativeExists(vh_hash::SET_VEHICLE_ON_GROUND_PROPERLY))) {
        vh_invoke<void>(vh_hash::SET_VEHICLE_ON_GROUND_PROPERLY, veh);
    }
    push_log("[ok] Veiculo reparado");
}

static void cmd_delveh(const std::vector<std::string>&) {
    if (!has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") ||
        !has_native(vh_hash::GET_VEHICLE_PED_IS_IN, "GET_VEHICLE_PED_IS_IN") ||
        !has_native(vh_hash::DELETE_VEHICLE, "DELETE_VEHICLE")) {
        return;
    }
    uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
    uint64_t veh = vh_invoke<uint64_t>(vh_hash::GET_VEHICLE_PED_IS_IN, ped, FALSE);
    if (!veh) {
        push_log("[!] Entre em um veiculo primeiro");
        return;
    }
    vh_invoke<void>(vh_hash::DELETE_VEHICLE, &veh);
    push_log("[ok] Veiculo deletado");
}

static void cmd_weather(const std::vector<std::string>& args) {
    if (args.empty()) {
        push_log("[!] Uso: weather <clear|sunny|clouds|rain|storm|fog>");
        return;
    }
    if (!has_native(vh_hash::SET_WEATHER_TYPE, "SET_WEATHER_TYPE")) return;
    vh_invoke<void>(vh_hash::SET_WEATHER_TYPE, args[0].c_str());
    push_log("[ok] Clima: " + args[0]);
}

static void cmd_time(const std::vector<std::string>& args) {
    if (args.empty()) {
        push_log("[!] Uso: time <0-23> [0-59]");
        return;
    }
    int h = std::clamp(std::atoi(args[0].c_str()), 0, 23);
    int m = (args.size() > 1) ? std::clamp(std::atoi(args[1].c_str()), 0, 59) : 0;
    if (!has_native(vh_hash::SET_CLOCK_TIME, "SET_CLOCK_TIME")) return;
    vh_invoke<void>(vh_hash::SET_CLOCK_TIME, h, m, 0);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[ok] Horario: %02d:%02d", h, m);
    push_log(buf);
}

static void cmd_speed(const std::vector<std::string>& args) {
    float scale = args.empty() ? 1.0f : static_cast<float>(std::atof(args[0].c_str()));
    scale = std::clamp(scale, 0.1f, 2.0f);
    if (!has_native(vh_hash::SET_TIME_SCALE, "SET_TIME_SCALE")) return;
    vh_invoke<void>(vh_hash::SET_TIME_SCALE, scale);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[ok] Velocidade: %.2fx", scale);
    push_log(buf);
}

static void cmd_tp(const std::vector<std::string>& args) {
    if (args.size() < 3) {
        push_log("[!] Uso: tp <x> <y> <z>");
        return;
    }
    if (!has_native(vh_hash::PLAYER_PED_ID, "PLAYER_PED_ID") ||
        !has_native(vh_hash::SET_ENTITY_COORDS, "SET_ENTITY_COORDS")) {
        return;
    }
    float x = static_cast<float>(std::atof(args[0].c_str()));
    float y = static_cast<float>(std::atof(args[1].c_str()));
    float z = static_cast<float>(std::atof(args[2].c_str()));
    uint64_t ped = vh_invoke<uint64_t>(vh_hash::PLAYER_PED_ID);
    vh_invoke<void>(vh_hash::SET_ENTITY_COORDS, ped, x, y, z, FALSE, FALSE, FALSE, TRUE);
    push_log("[ok] Teleportado");
}

static void cmd_set(const std::vector<std::string>& args) {
    if (args.empty()) {
        push_log("[!] Uso: set <time|weather|speed|god> <valor>");
        return;
    }
    std::string sub = to_lower(args[0]);
    std::vector<std::string> rest(args.begin() + 1, args.end());
    if (sub == "time")    return cmd_time(rest);
    if (sub == "weather") return cmd_weather(rest);
    if (sub == "speed")   return cmd_speed(rest);
    if (sub == "god")     return cmd_god(rest);
    push_log("[!] Subcomando desconhecido em 'set': " + sub);
}

static const CommandDef g_commands[] = {
    { "spawn",   "spawn <veiculo>",          "Spawna veiculo na sua frente",  cmd_spawn   },
    { "car",     "car <veiculo>",            "Atalho para spawn <veiculo>",   cmd_spawn   },
    { "set",     "set <time|weather|speed>", "Ajusta hora, clima, velocidade",cmd_set     },
    { "heal",    "heal",                     "Restaura vida e colete",        cmd_heal    },
    { "god",     "god [on|off]",             "Liga/desliga invencibilidade",  cmd_god     },
    { "repair",  "repair",                   "Repara e desvira o veiculo",    cmd_repair  },
    { "fix",     "fix",                      "Atalho para repair",            cmd_repair  },
    { "dv",      "dv",                       "Deleta o veiculo atual",        cmd_delveh  },
    { "weather", "weather <tipo>",           "Troca o clima do jogo",         cmd_weather },
    { "time",    "time <hora> [min]",        "Altera o horario do jogo",      cmd_time    },
    { "speed",   "speed <0.1..2.0>",         "Altera a velocidade do tempo",  cmd_speed   },
    { "tp",      "tp <x> <y> <z>",           "Teleporta para coordenadas",    cmd_tp      },
    { "help",    "help",                     "Lista todos os comandos",       cmd_help    },
    { "clear",   "clear",                    "Limpa o historico do chat",     cmd_clear   },
};

static void cmd_help(const std::vector<std::string>&) {
    push_log("Comandos: spawn, car, set, heal, god, repair, fix, dv, weather, time, speed, tp, clear");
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

    push_log("> " + line);
    auto toks = tokenize(line);
    if (toks.empty()) return;

    std::string cmd_name = to_lower(toks[0]);
    std::vector<std::string> args(toks.begin() + 1, toks.end());

    for (const auto& cmd : g_commands) {
        if (cmd_name == cmd.name) {
            cmd.fn(args);
            return;
        }
    }
    push_log("[!] Comando desconhecido: " + cmd_name + " (use help)");
}

// ============================================================
// Input & Overlay
// ============================================================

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
    std::deque<std::string> log;
    int sug_idx = 0;

    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        is_open = g_state.open;
        input   = g_state.input;
        log     = g_state.log;
        sug_idx = g_state.suggestion_idx;
    }

    if (!is_open) return;

    auto suggestions = filter_suggestions(input);

    const float x = 0.025f;
    const float w = 0.42f;
    const float row_h = 0.028f;
    const float input_y = 0.72f;

    if (!log.empty()) {
        float lh = static_cast<float>(log.size()) * row_h + 0.012f;
        float ly = input_y - lh - 0.008f;
        g_vh.drawRect(x, ly, w, lh, 12, 14, 18, 180);
        for (size_t i = 0; i < log.size(); ++i) {
            g_vh.drawText(log[i].c_str(), x + 0.01f, ly + 0.006f + static_cast<float>(i) * row_h, 0.32f, 220, 228, 238, 240);
        }
    }

    g_vh.drawRect(x, input_y, w, 0.036f, 16, 18, 24, 230);
    g_vh.drawRect(x, input_y, 0.003f, 0.036f, 0, 200, 150, 255);
    std::string prompt = "> " + input + "_";
    g_vh.drawText(prompt.c_str(), x + 0.01f, input_y + 0.007f, 0.36f, 255, 255, 255, 255);

    if (!suggestions.empty()) {
        float sy = input_y + 0.040f;
        float sh = static_cast<float>(suggestions.size()) * row_h + 0.010f;
        g_vh.drawRect(x, sy, w, sh, 12, 14, 18, 215);
        for (size_t i = 0; i < suggestions.size(); ++i) {
            float ry = sy + 0.005f + static_cast<float>(i) * row_h;
            bool selected = (static_cast<int>(i) == sug_idx);
            if (selected) {
                g_vh.drawRect(x + 0.004f, ry - 0.002f, w - 0.008f, row_h, 0, 200, 150, 75);
            }
            std::string line = std::string(suggestions[i]->usage) + "  -  " + suggestions[i]->desc;
            g_vh.drawText(line.c_str(), x + 0.01f, ry, 0.30f,
                          selected ? 255 : 200,
                          selected ? 255 : 210,
                          selected ? 255 : 220,
                          245);
        }
    }
}

static void script_main() {
    push_log("Command Bar pronta (Page Down: abrir, Tab: completar)");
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
        g_vh.scriptWait(0);
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = hModule;
        DisableThreadLibraryCalls(hModule);
        if (g_vh.load()) {
            g_vh.scriptRegister(hModule, script_main);
            g_vh.keyboardHandlerRegister(on_keyboard);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_vh.keyboardHandlerUnregister) g_vh.keyboardHandlerUnregister(on_keyboard);
        if (g_vh.scriptUnregister) g_vh.scriptUnregister(hModule);
    }
    return TRUE;
}
