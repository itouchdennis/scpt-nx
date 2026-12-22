// Pandora Tomorrow's console commands from the host: through the player controller's script ConsoleCommand (Actor's
// native, as the game's own console would send a line: the controller, its pawn, then the engine). A test aid:
// SCPT_CONSOLE=<file> (on the Switch sdmc:/switch/scpt/console.txt, put there over FTP) is read twice a second, each
// line run and the file removed (e.g. "open 1_1_2_EMBASSY", "ghost", "god"); the output goes to the log. Lines
// starting with ! are the host's scripted pad on port 0, run one after another with the commands: "!press A 200"
// (ms), "!hold LT 1500", "!stick <lx> <ly> <rx> <ry> <ms>" (-1..1), "!wait <ms>".
#include "game/console.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "port/port.h"
#include "scpt/scpt.h"
#include "scpt/unreal.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

std::mutex g_lock;
std::vector<std::string> g_queue;   // under g_lock
std::atomic<uint16_t> g_pad_buttons{0};  // port 0's as the game reads them

// the scripted pad: one step at a time, a command step runs at once
struct Step {
    std::string command;  // a console command, or empty for a pad step
    uint16_t buttons = 0;
    uint8_t analog[8] = {};
    float lx = 0, ly = 0, rx = 0, ry = 0;
    int ms = 0;
};
std::deque<Step> g_steps;  // under g_lock
std::chrono::steady_clock::time_point g_step_end{};
bool g_step_started = false;

Step Parse(const std::string& line) {
    Step st;
    if (line.rfind("!funcs", 0) == 0 || line.rfind("!call", 0) == 0 || line.rfind("!peek", 0) == 0 || line.rfind("!poke", 0) == 0 || line.rfind("!dump", 0) == 0 || line.rfind("!trace", 0) == 0 || line.rfind("!withbool", 0) == 0 || line.rfind("!props", 0) == 0 || line.rfind("!classes", 0) == 0 || line.rfind("!find", 0) == 0 || line.rfind("!lights", 0) == 0 || line.rfind("!tp", 0) == 0 || line.rfind("!rot", 0) == 0 ||
        line.rfind("!where", 0) == 0) {
        st.command = line;  // a host command, run at its turn like a console command
        return st;
    }
    std::istringstream in(line.substr(1));
    std::string op;
    in >> op;
    if (op == "press" || op == "hold") {
        std::string b;
        in >> b >> st.ms;
        static const char* kDigital[] = {"UP", "DOWN", "LEFT", "RIGHT", "START", "BACK", "LS", "RS"};
        static const char* kAnalog[] = {"A", "B", "X", "Y", "BLACK", "WHITE", "LT", "RT"};
        for (int i = 0; i < 8; i++) {
            if (b == kDigital[i]) st.buttons = uint16_t(1u << i);
            if (b == kAnalog[i]) st.analog[i] = 255;
        }
        if (b == "STICKS") st.buttons = 0xC0;  // both held in
        if (!st.ms) st.ms = 200;
    } else if (op == "stick") {
        in >> st.lx >> st.ly >> st.rx >> st.ry >> st.ms;
    } else if (op == "wait") {
        in >> st.ms;
    }
    return st;
}
std::vector<std::string> g_output;  // under g_lock

constexpr uint32_t kStateFrame = 0xC;
constexpr uint32_t kBoolMask = 0x54;  // UBoolProperty: BitMask (after UProperty's 0x54 bytes)  // UObject: FStateFrame* (a level's controller has one, the class default not)

uint32_t PlayerController() {
    static uint32_t class_name = ~0u;
    if (class_name == ~0u) class_name = ue::FindName("EPlayerController");
    if (class_name == ~0u) return 0;
    return ue::EachObject(class_name, [](uint32_t obj) { return R32(obj + kStateFrame) != 0; });
}

std::string Narrow(uint32_t fstring) {
    std::string s;
    uint32_t data = R32(fstring), n = R32(fstring + ue::kArrayNum);
    for (uint32_t i = 0; data && i < n && i < 2000; i++) {
        uint16_t c = R16(data + i * 2);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    return s;
}

float F32(uint32_t a) {
    uint32_t v = R32(a);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

std::string Lower(std::string_view v) {
    std::string s(v);
    for (char& c : s) c = char(std::tolower(uint8_t(c)));
    return s;
}

// the host's own commands: !find <class text> [most], !lights [distance], !tp x y z, !rot pitch yaw, !where
void HostCommand(X86Context& ctx, uint32_t pc, const std::string& line) {
    std::istringstream in(line.substr(1));
    std::string op;
    in >> op;
    uint32_t pawn_off = ue::PropertyOffset(ue::ObjectClass(pc), "Pawn");
    uint32_t pawn = pawn_off != ~0u ? R32(pc + pawn_off) : 0;
    if (op == "find") {
        std::string what;
        in >> what;
        what = Lower(what);
        int shown = 0, most = 80;
        in >> most;
        if (most <= 0) most = 80;
        for (uint32_t i = 0, n = ue::ObjectCount(); i < n && shown < most; i++) {
            uint32_t obj = ue::ObjectAt(i);
            if (!obj || !ue::Valid(obj)) continue;
            uint32_t cls = ue::ObjectClass(obj);
            std::string cname = Lower(ue::NameText(ue::ObjectName(cls)));
            if (cname.find(what) == std::string::npos) continue;
            std::string_view oname = ue::NameText(ue::ObjectName(obj));
            if (oname.rfind("Default__", 0) == 0) continue;
            uint32_t loc = ue::PropertyOffset(cls, "Location");
            if (loc == ~0u) continue;
            LOGI("console: find %08X %.*s (%s) at %.0f %.0f %.0f", obj, int(oname.size()), oname.data(), cname.c_str(),
                 F32(obj + loc), F32(obj + loc + 4), F32(obj + loc + 8));
            shown++;
        }
        LOGI("console: find %s: %d shown", what.c_str(), shown);
    } else if (op == "lights") {  // !lights [distance]: the lit light actors that near Sam, how they shine and change
        float reach = 0;
        in >> reach;
        uint32_t ploc = pawn ? ue::PropertyOffset(ue::ObjectClass(pawn), "Location") : ~0u;
        float sx = 0, sy = 0;
        if (ploc != ~0u) sx = F32(pawn + ploc), sy = F32(pawn + ploc + 4);
        int shown = 0;
        for (uint32_t i = 0, n = ue::ObjectCount(); i < n; i++) {
            uint32_t obj = ue::ObjectAt(i);
            if (!obj || !ue::Valid(obj)) continue;
            uint32_t cls = ue::ObjectClass(obj);
            std::string_view cname = ue::NameText(ue::ObjectName(cls));
            if (cname.find("Light") == std::string_view::npos) continue;
            std::string_view oname = ue::NameText(ue::ObjectName(obj));
            if (oname.rfind("Default__", 0) == 0) continue;
            uint32_t loc = ue::PropertyOffset(cls, "Location"), type = ue::PropertyOffset(cls, "LightType"),
                     rot = ue::PropertyOffset(cls, "Rotation");
            if (loc == ~0u || type == ~0u || rot == ~0u) continue;
            // LightType, Effect, Brightness, Hue, Saturation, Radius, Period, Phase, Cone: bytes in a row
            uint32_t a = R32(obj + type), b = R32(obj + type + 4);
            if (!(a & 0xFF)) continue;
            float x = F32(obj + loc), y = F32(obj + loc + 4), z = F32(obj + loc + 8);
            float d = std::sqrt((x - sx) * (x - sx) + (y - sy) * (y - sy));
            if (reach > 0 && d > reach) continue;
            LOGI("console: light %08X %.*s (%.*s) at %.0f %.0f %.0f, %.0f away, pitch %d yaw %d, type %u effect %u "
                 "brightness %u hue %u saturation %u radius %u period %u phase %u",
                 obj, int(oname.size()), oname.data(), int(cname.size()), cname.data(), x, y, z, d,
                 int(R32(obj + rot)), int(R32(obj + rot + 4)), a & 0xFF, a >> 8 & 0xFF, a >> 16 & 0xFF, a >> 24,
                 b & 0xFF, b >> 8 & 0xFF, b >> 16 & 0xFF, b >> 24);
            shown++;
        }
        LOGI("console: %d lights", shown);
    } else if (op == "props") {  // !props <hex object> [name text]: its properties (own and parents'), one a line
        std::string hex, filter;
        in >> hex >> filter;
        filter = Lower(filter);
        uint32_t obj = uint32_t(std::strtoul(hex.c_str(), nullptr, 16));
        for (uint32_t c = ue::Valid(obj) ? ue::ObjectClass(obj) : 0; c && ue::Valid(c); c = R32(c + ue::kSuper)) {
            for (uint32_t f = R32(c + ue::kChildren); f && ue::Valid(f); f = R32(f + ue::kNext)) {
                std::string_view fcls = ue::NameText(ue::ObjectName(ue::ObjectClass(f)));
                if (fcls.find("Property") == std::string_view::npos) continue;
                std::string_view fname = ue::NameText(ue::ObjectName(f));
                if (!filter.empty() && Lower(fname).find(filter) == std::string::npos) continue;
                uint32_t off = R32(f + ue::kPropertyOffset);
                if (off > 0x2000) continue;
                uint32_t v = R32(obj + off);
                if (fcls == "BoolProperty") v = (v & R32(f + kBoolMask)) ? 1 : 0;
                LOGI("console: prop %.*s.%.*s %.*s +%X = %08X (%g)", int(ue::NameText(ue::ObjectName(c)).size()),
                     ue::NameText(ue::ObjectName(c)).data(), int(fname.size()), fname.data(), int(fcls.size()),
                     fcls.data(), off, v, double(F32(obj + off)));
            }
        }
    } else if (op == "funcs") {  // !funcs <hex object or class name> [name text]: the script functions of its class
        std::string what, filter;
        in >> what >> filter;
        filter = Lower(filter);
        uint32_t obj = uint32_t(std::strtoul(what.c_str(), nullptr, 16));
        if (!ue::Valid(obj)) obj = ue::EachObject(ue::FindName(what), [](uint32_t) { return true; });
        uint32_t fname = ue::FindName("Function");
        for (uint32_t c = obj ? ue::ObjectClass(obj) : 0; c && ue::Valid(c); c = R32(c + ue::kSuper)) {
            std::string out;
            for (uint32_t f = R32(c + ue::kChildren); f && ue::Valid(f); f = R32(f + ue::kNext)) {
                if (ue::ObjectName(ue::ObjectClass(f)) != fname) continue;
                std::string n(ue::NameText(ue::ObjectName(f)));
                if (filter.empty() || Lower(n).find(filter) != std::string::npos) out += n + " ";
            }
            std::string_view cn = ue::NameText(ue::ObjectName(c));
            if (!out.empty()) LOGI("console: funcs %.*s: %s", int(cn.size()), cn.data(), out.c_str());
            if (cn == "Object") break;
        }
    } else if (op == "call") {  // !call <hex object or class name> <function>: called without parameters
        std::string what, fn;
        in >> what >> fn;
        uint32_t obj = uint32_t(std::strtoul(what.c_str(), nullptr, 16));
        if (!ue::Valid(obj)) obj = ue::EachObject(ue::FindName(what), [](uint32_t) { return true; });
        uint32_t f = obj ? ue::FindField(ue::ObjectClass(obj), ue::FindName(fn)) : 0;
        if (f) {
            static uint32_t parms = 0;
            if (!parms) parms = mem::AllocSystem(0x400);
            std::memset(HostPtr(parms), 0, 0x400);
            // its parameters (the function's properties, in order) take the numbers given, a bool its bit
            std::string params;
            for (uint32_t p = R32(f + ue::kChildren); p && ue::Valid(p); p = R32(p + ue::kNext)) {
                std::string_view pc = ue::NameText(ue::ObjectName(ue::ObjectClass(p)));
                if (pc.find("Property") == std::string_view::npos) continue;
                uint32_t off = R32(p + ue::kPropertyOffset);
                std::string v;
                bool given = static_cast<bool>(in >> v);
                if (given && off < 0x3F0) {
                    if (pc == "FloatProperty") {
                        float x = std::strtof(v.c_str(), nullptr);
                        std::memcpy(HostPtr(parms + off), &x, 4);
                    } else if (pc == "BoolProperty") {
                        W32(parms + off, std::atoi(v.c_str()) ? R32(p + kBoolMask) : 0);
                    } else {
                        W32(parms + off, uint32_t(std::strtol(v.c_str(), nullptr, 0)));
                    }
                }
                params += std::string(ue::NameText(ue::ObjectName(p))) + "(" + std::string(pc) + ")" + (given ? "=" + v : "") + " ";
            }
            LOGI("console: call %s parameters: %s", fn.c_str(), params.c_str());
            ue::ProcessEvent(ctx, obj, f, parms);
        }
        LOGI("console: call %s.%s on %08X: %s", what.c_str(), fn.c_str(), obj, f ? "done" : "no such function");
    } else if (op == "peek") {  // !peek <hex address> [dwords]: guest memory as hex and float
        std::string hex;
        uint32_t n = 4;
        in >> hex >> n;
        uint32_t a = uint32_t(std::strtoul(hex.c_str(), nullptr, 16));
        for (uint32_t i = 0; i < n && i < 64; i++)
            LOGI("console: peek %08X = %08X (%g)", a + i * 4, R32(a + i * 4), double(F32(a + i * 4)));
    } else if (op == "poke") {  // !poke <hex address> <hex dword>
        std::string hex, value;
        in >> hex >> value;
        W32(uint32_t(std::strtoul(hex.c_str(), nullptr, 16)), uint32_t(std::strtoul(value.c_str(), nullptr, 16)));
#ifndef __SWITCH__
    } else if (op == "dump") {  // the title's memory into guest_*.bin (as F11), for tools/ue
        port::DumpGuestMemory();
#endif
    } else if (op == "trace") {  // the next frame traced, draw by draw (as F9: dumps/ beside the log)
        gpu::g_trace_request = true;
        LOGI("console: trace requested");
    } else if (op == "withbool") {  // !withbool <name>: the actors with that bool property set
        std::string name;
        in >> name;
        uint32_t fname = ue::FindName(name);
        int shown = 0;
        for (uint32_t i = 0, n = ue::ObjectCount(); i < n && shown < 60; i++) {
            uint32_t obj = ue::ObjectAt(i);
            if (!obj || !ue::Valid(obj)) continue;
            uint32_t cls = ue::ObjectClass(obj);
            uint32_t f = ue::FindField(cls, fname);
            if (!f) continue;
            std::string_view oname = ue::NameText(ue::ObjectName(obj));
            if (oname.rfind("Default__", 0) == 0) continue;
            if (!(R32(obj + R32(f + ue::kPropertyOffset)) & R32(f + kBoolMask))) continue;
            uint32_t loc = ue::PropertyOffset(cls, "Location");
            LOGI("console: withbool %08X %.*s (%.*s) at %.0f %.0f %.0f", obj, int(oname.size()), oname.data(),
                 int(ue::NameText(ue::ObjectName(cls)).size()), ue::NameText(ue::ObjectName(cls)).data(),
                 loc != ~0u ? F32(obj + loc) : 0.0f, loc != ~0u ? F32(obj + loc + 4) : 0.0f,
                 loc != ~0u ? F32(obj + loc + 8) : 0.0f);
            shown++;
        }
        LOGI("console: withbool %s: %d", name.c_str(), shown);
    } else if (op == "classes") {  // every class with a Location that has live objects, and how many
        std::vector<std::pair<uint32_t, int>> seen;
        for (uint32_t i = 0, n = ue::ObjectCount(); i < n; i++) {
            uint32_t obj = ue::ObjectAt(i);
            if (!obj || !ue::Valid(obj)) continue;
            uint32_t cls = ue::ObjectClass(obj);
            auto it = std::find_if(seen.begin(), seen.end(), [&](auto& p) { return p.first == cls; });
            if (it == seen.end()) seen.push_back({cls, 1});
            else it->second++;
        }
        std::string all;
        for (auto& [cls, count] : seen)
            if (ue::PropertyOffset(cls, "Location") != ~0u)
                all += std::string(ue::NameText(ue::ObjectName(cls))) + "(" + std::to_string(count) + ") ";
        LOGI("console: classes %s", all.c_str());
    } else if (op == "tp" && pawn) {
        float v[3] = {};
        in >> v[0] >> v[1] >> v[2];
        uint32_t fn = ue::FindField(ue::ObjectClass(pawn), ue::FindName("SetLocation"));
        static uint32_t parms = 0;
        if (!parms) parms = mem::AllocSystem(0x40);
        std::memset(HostPtr(parms), 0, 0x40);
        std::memcpy(HostPtr(parms), v, 12);
        if (fn) ue::ProcessEvent(ctx, pawn, fn, parms);
        bool moved = fn && R32(parms + 12);
        if (!moved) {  // (a native SetLocation refuses a spot it would encroach on): the Location itself, ghost on
            uint32_t loc = ue::PropertyOffset(ue::ObjectClass(pawn), "Location");
            if (loc != ~0u) std::memcpy(HostPtr(pawn + loc), v, 12);
        }
        LOGI("console: tp %.0f %.0f %.0f: SetLocation %08X %s", v[0], v[1], v[2], fn, moved ? "moved" : "refused, Location written");
    } else if (op == "rot") {
        int pitch = 0, yaw = 0;
        in >> pitch >> yaw;
        uint32_t rot = ue::PropertyOffset(ue::ObjectClass(pc), "Rotation");
        if (rot != ~0u) W32(pc + rot, uint32_t(pitch)), W32(pc + rot + 4, uint32_t(yaw));
    }
    if (pawn) {
        uint32_t loc = ue::PropertyOffset(ue::ObjectClass(pawn), "Location");
        uint32_t rot = ue::PropertyOffset(ue::ObjectClass(pc), "Rotation");
        if (loc != ~0u && rot != ~0u)
            LOGI("console: Sam at %.0f %.0f %.0f, view pitch %d yaw %d", F32(pawn + loc), F32(pawn + loc + 4),
                 F32(pawn + loc + 8), int32_t(R32(pc + rot)), int32_t(R32(pc + rot + 4)));
    }
}

// controller.ConsoleCommand(command): false when there is no controller yet (kept for the next try)
bool Run(X86Context& ctx, const std::string& command) {
    uint32_t pc = PlayerController();
    if (!pc) return false;
    if (command[0] == '!') {
        HostCommand(ctx, pc, command);
        return true;
    }
    uint32_t fn = ue::FindField(ue::ObjectClass(pc), ue::FindName("ConsoleCommand"));
    if (!fn) {
        LOGW("console: %08X has no ConsoleCommand", pc);
        return true;
    }
    static uint32_t parms = 0;
    if (!parms) parms = mem::AllocSystem(0x100);
    std::memset(HostPtr(parms), 0, 0x100);
    std::u16string text(command.begin(), command.end());
    ue::HostString(parms, text);
    ue::ProcessEvent(ctx, pc, fn, parms);
    uint32_t ret = R32(fn + ue::kParms) >> 16;
    std::string out = ret && ret < 0xF0 ? Narrow(parms + ret) : std::string();
    LOGI("console: %s -> \"%s\"", command.c_str(), out.c_str());
    std::lock_guard lock(g_lock);
    if (!out.empty() && g_output.size() < 1000) g_output.push_back(out);
    return true;
}

}  // namespace

namespace game {

void QueueCommand(std::string command, Route) {
    std::lock_guard lock(g_lock);
    g_queue.push_back(std::move(command));
}

void RunCommands(X86Context&, uint32_t, uint32_t) {}

std::vector<std::string> TakeOutput() {
    std::lock_guard lock(g_lock);
    std::vector<std::string> out;
    out.swap(g_output);
    return out;
}

const std::vector<LevelList>& Levels() {
    static const std::vector<LevelList> kLevels = {
        {"SOLO",
         {"0_0_1_Handcuff", "1_1_1_EMBASSY", "1_1_2_EMBASSY", "2_1_1_LAB", "2_1_2_LAB", "2_2_1_Train", "3_1_1_MARKET",
          "3_1_2_MARKET", "3_1_3_MARKET", "4_1_1_village", "4_1_2_village", "4_1_3_village", "4_2_1_Dock", "4_2_2_Dock",
          "4_3_1_TV", "4_3_2_TV", "5_1_1_LAX", "5_1_2_LAX"}},
    };
    return kLevels;
}

}  // namespace game

namespace scpt {

// the file's lines into the script, twice a second; from Swap and from each pad read (a screen that waits for a
// button without presenting frames still takes the script's presses)
void ReadScript() {
#ifdef SCPT_SWITCH
    // on the console: the file in the game's folder, put there over FTP while the game runs
    static const char* file = getenv("SCPT_CONSOLE") ? getenv("SCPT_CONSOLE") : "sdmc:/switch/scpt/console.txt";
#else
    static const char* file = getenv("SCPT_CONSOLE");
#endif
    if (!file || !*file) return;
    static bool said = false;
    if (!said) said = true, LOGI("console: reading %s", file);
    static std::chrono::steady_clock::time_point next{};
    auto now = std::chrono::steady_clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(500);
    std::ifstream in(file);
    if (!in) return;
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(line);
    }
    in.close();
    std::remove(file);
    LOGI("console: %zu lines from %s", lines.size(), file);
    std::lock_guard lock(g_lock);
    for (auto& l : lines) {
        if (l == "!trace") {  // (at once: a screen that presents without Swap runs no script commands)
            gpu::g_trace_request = true;
            LOGI("console: trace requested");
            continue;
        }
        if (l[0] == '!') g_steps.push_back(Parse(l));
        else {
            Step st;
            st.command = l;
            g_steps.push_back(st);
        }
    }
}

// the pad steps at the script's front: started, and taken off when their time is up; under g_lock
void AdvancePad() {
    auto now = std::chrono::steady_clock::now();
    while (!g_steps.empty() && g_steps.front().command.empty()) {
        if (!g_step_started) {
            g_step_started = true;
            g_step_end = now + std::chrono::milliseconds(g_steps.front().ms);
            return;
        }
        if (now < g_step_end) return;
        g_steps.pop_front();
        g_step_started = false;
    }
}

// autoexec.txt beside the game (sdmc:/switch/scpt/autoexec.txt; Linux: SCPT_AUTOEXEC=<file>): its lines run each
// time a level's player controller appears, e.g. "god" for a whole playthrough, "@<map> <line>" in that map only;
// the file stays
void AutoExec() {
#ifdef SCPT_SWITCH
    static const char* file = getenv("SCPT_AUTOEXEC") ? getenv("SCPT_AUTOEXEC") : "sdmc:/switch/scpt/autoexec.txt";
#else
    static const char* file = getenv("SCPT_AUTOEXEC");
#endif
    if (!file || !*file) return;
    static uint32_t last = 0;
    static int wait = 0;
    if (wait-- > 0) return;
    wait = 30;
    uint32_t pc = PlayerController();
    if (!pc || pc == last) return;
    last = pc;
    std::ifstream in(file);
    if (!in) return;
    // the map: the package the controller's level is in ("@<map> <line>" runs in that map only)
    std::string map;
    for (uint32_t o = pc; o && ue::Valid(o); o = R32(o + ue::kOuter)) map = std::string(ue::NameText(ue::ObjectName(o)));
    std::string line;
    std::lock_guard lock(g_lock);
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '@') {
            size_t sp = line.find(' ');
            if (sp == std::string::npos || Lower(line.substr(1, sp - 1)) != Lower(map)) continue;
            line = line.substr(sp + 1);
        }
        Step st;
        if (line[0] == '!') st = Parse(line);
        else st.command = line;
        g_steps.push_back(st);
    }
    LOGI("console: %s for the controller %08X in %s", file, pc, map.c_str());
}

// Sam's place in the log every few seconds while he moves, with the clock time: a screenshot's time (the album names
// it) finds the spot to reproduce a report at with !tp / !rot. show_position = true in scpt.toml also shows it under
// the FPS counter, in every screenshot
void LogWhere() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next{}, next_log{};
    static float last[5] = {1e30f, 0, 0, 0, 0};
    clock::time_point now = clock::now();
    if (now < next) return;
    next = now + std::chrono::milliseconds(250);
    uint32_t pc = PlayerController();
    if (!pc) return;
    uint32_t pawn_off = ue::PropertyOffset(ue::ObjectClass(pc), "Pawn");
    uint32_t pawn = pawn_off != ~0u ? R32(pc + pawn_off) : 0;
    if (!pawn || !ue::Valid(pawn)) return;
    uint32_t loc = ue::PropertyOffset(ue::ObjectClass(pawn), "Location");
    uint32_t rot = ue::PropertyOffset(ue::ObjectClass(pc), "Rotation");
    if (loc == ~0u || rot == ~0u) return;
    float p[5] = {F32(pawn + loc), F32(pawn + loc + 4), F32(pawn + loc + 8), float(int32_t(R32(pc + rot))),
                  float(int32_t(R32(pc + rot + 4)) & 0xFFFF)};
    std::string map;
    for (uint32_t o = pc; o && ue::Valid(o); o = R32(o + ue::kOuter)) map = std::string(ue::NameText(ue::ObjectName(o)));
    if (app::Get().show_position) {
        char line[160];
        std::snprintf(line, sizeof line, "%s  X %.0f  Y %.0f  Z %.0f  PITCH %.0f  YAW %.0f", map.c_str(), p[0], p[1], p[2],
                      p[3], p[4]);
        std::lock_guard lock(app::g_debug_mu);
        app::g_debug_text = line;
    }
    float moved = std::abs(p[0] - last[0]) + std::abs(p[1] - last[1]) + std::abs(p[2] - last[2]);
    if (now < next_log || (moved < 16 && std::abs(p[3] - last[3]) < 1000 && std::abs(p[4] - last[4]) < 1000)) return;
    next_log = now + std::chrono::seconds(2);
    std::copy(p, p + 5, last);
    std::time_t t = std::time(nullptr);
    char hms[16] = "?";
    if (std::tm* lt = std::localtime(&t)) std::strftime(hms, sizeof(hms), "%H:%M:%S", lt);
    LOGI("where: %s %s: Sam at %.0f %.0f %.0f, view pitch %.0f yaw %.0f (!tp %.0f %.0f %.0f / !rot %.0f %.0f)", hms,
         map.c_str(), p[0], p[1], p[2], p[3], p[4], p[0], p[1], p[2], p[3], p[4]);
}

// show_position's trace: both sticks held in for a second write the next frame's draws, its shadow maps (dumps/) and
// the lights near Sam into the log, for a picture that is wrong on the console only
void TraceButtons() {
    using clock = std::chrono::steady_clock;
    static clock::time_point since{}, shown{};
    static bool held = false, done = false;
    if (!app::Get().show_position) return;
    clock::time_point now = clock::now();
    bool both = (g_pad_buttons.load() & 0xC0) == 0xC0;
    if (both && !held) since = now, done = false;
    held = both;
    if (both && !done && now - since > std::chrono::seconds(1)) {
        done = true;
        shown = now;
        gpu::g_trace_request = true;
        LOGI("console: trace requested with the sticks");
        std::lock_guard lock(g_lock);
        for (const char* l : {"!where", "!lights 1500"}) g_steps.push_back(Parse(l));
    }
    if (shown != clock::time_point{} && now - shown < std::chrono::seconds(4)) {
        std::lock_guard lock(app::g_debug_mu);
        app::g_debug_text = "TRACE WRITTEN TO THE LOG";
    }
}

void ConsoleTick(X86Context& ctx) {
    ReadScript();
    AutoExec();
    LogWhere();
    TraceButtons();
    // the script: commands at their turn, pad steps until their time is up
    for (;;) {
        Step st;
        {
            std::lock_guard lock(g_lock);
            AdvancePad();
            if (g_steps.empty() || g_steps.front().command.empty()) break;
            st = g_steps.front();
        }
        if (!Run(ctx, st.command)) break;  // no controller yet
        std::lock_guard lock(g_lock);
        g_steps.pop_front();
    }
    std::vector<std::string> queue;
    {
        std::lock_guard lock(g_lock);
        queue.swap(g_queue);
    }
    for (size_t i = 0; i < queue.size(); i++)
        if (!Run(ctx, queue[i])) {  // no controller yet: the rest waits
            std::lock_guard lock(g_lock);
            g_queue.insert(g_queue.begin(), queue.begin() + long(i), queue.end());
            break;
        }
}

// the scripted pad step's buttons and sticks over port 0's
void ScriptPad(input::Pad& pad) {
    ReadScript();
    g_pad_buttons = pad.buttons;
    std::lock_guard lock(g_lock);
    AdvancePad();
    if (g_steps.empty() || !g_step_started || !g_steps.front().command.empty()) return;
    const Step& st = g_steps.front();
    pad.buttons |= st.buttons;
    for (int i = 0; i < 8; i++) pad.analog[i] = std::max(pad.analog[i], st.analog[i]);
    auto axis = [](float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); };
    if (st.lx || st.ly) pad.lx = axis(st.lx), pad.ly = axis(st.ly);
    if (st.rx || st.ry) pad.rx = axis(st.rx), pad.ry = axis(st.ry);
    g_pad_buttons = pad.buttons;
}

}  // namespace scpt
