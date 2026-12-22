#include "gpu/shader_list.h"

#include "core/log.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace gpu::shader_list {

namespace {

// levels: a bit for each level (kLevels) whose draws need the row
struct ProgramRow {
    uint32_t levels;
    uint64_t program;
    uint16_t regs;
    uint64_t decode;
    uint8_t quad;
};
struct FixedRow {
    uint32_t levels;
    uint16_t regs;
    uint8_t pretransformed;
    uint64_t decode;
    uint8_t quad;
    uint32_t light, types, tex[4];
};
// tex: a TexInfo's bytes, kind lowest
struct CombinerRow {
    uint32_t levels;
    uint64_t combiners;
    uint32_t modes, tex[4];
    uint8_t alphakill, flat, two_sided, quad, alphatest;
};
struct StagesRow {
    uint32_t levels;
    uint32_t ff[4][9], tex[4];
    uint8_t alphakill, flat, two_sided, proj, quad, alphatest;
};

// each table sorted, the first two by their hash; a row of zeros ends it
constexpr const char* kLevels[] = {
#define LEVEL(name) #name,
#define PROGRAM(...)
#define FIXED(...)
#define COMBINERS(...)
#define STAGES(...)
#include "gpu/shader_list.inc"
#undef LEVEL
#undef PROGRAM
    nullptr};
#define LEVEL(name)
constexpr ProgramRow kPrograms[] = {
#define PROGRAM(...) {__VA_ARGS__},
#include "gpu/shader_list.inc"
#undef PROGRAM
#undef FIXED
    {}};
constexpr FixedRow kFixed[] = {
#define PROGRAM(...)
#define FIXED(...) {__VA_ARGS__},
#include "gpu/shader_list.inc"
#undef FIXED
#undef COMBINERS
    {}};
constexpr CombinerRow kCombiners[] = {
#define FIXED(...)
#define COMBINERS(...) {__VA_ARGS__},
#include "gpu/shader_list.inc"
#undef COMBINERS
#undef STAGES
    {}};
constexpr StagesRow kStages[] = {
#define COMBINERS(...)
#define STAGES(...) {__VA_ARGS__},
#include "gpu/shader_list.inc"
    {}};
#undef LEVEL
#undef PROGRAM
#undef FIXED
#undef COMBINERS
#undef STAGES

struct Entry {
    enum Kind : uint8_t { kProgram, kFixedFunction, kCombiner, kStage } kind;
    uint32_t row;
    uint32_t levels;
    std::shared_ptr<const std::vector<uint32_t>> program;  // kProgram
    std::shared_ptr<const PixelKey> key;                   // kCombiner: the combiners' part
};

std::mutex g_lock;
std::deque<Entry> g_entries;            // under g_lock
std::unordered_set<uint64_t> g_seen;    // under g_lock: hashes created before
std::function<void()> g_wake;           // under g_lock
int g_level = -1;                       // under g_lock: the one being played, in kLevels
std::atomic<size_t> g_waiting{0}, g_waiting_own{0};
std::atomic<bool> g_stopped{false};
std::atomic<int> g_taken{0};  // rows being built

uint64_t ProgramHash(const std::vector<uint32_t>& p) { return Hash(p.data(), p.size() * 4) | 1; }

PixelKey Combiners(const uint32_t* def) {
    PixelKey k;
    std::memset(&k, 0, sizeof(k));
    SetCombiners(def, k);
    return k;
}

uint32_t Pack(const TexInfo& t) {
    return uint32_t(t.kind) | uint32_t(t.rect) << 8 | uint32_t(t.shadow) << 16 | uint32_t(t.flags) << 24;
}
TexInfo Unpack(uint32_t v) { return {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)}; }

// what the level being played draws with: its rows, and any of a shader the title made since it started for the level
bool Own(const Entry& e) {
    return g_level < 0 || (e.levels >> g_level & 1) || e.kind == Entry::kProgram || e.kind == Entry::kCombiner;
}

void Count() {
    g_waiting = g_entries.size();
    // (sorted: its own are in front)
    g_waiting_own = size_t(std::partition_point(g_entries.begin(), g_entries.end(), Own) - g_entries.begin());
}

// the order the rows are built in: the level's own, then those of the levels after it, the title's shaders first in each
void Sort() {
    auto rank = [](const Entry& e) {
        constexpr int kLast = 64;
        uint32_t next = g_level < 0 ? e.levels : e.levels >> g_level;
        int level = g_level >= 0 && Own(e) ? 0 : next ? std::countr_zero(next) : kLast;
        return level * 2 + (e.kind != Entry::kProgram);
    };
    std::stable_sort(g_entries.begin(), g_entries.end(),
                     [&](const Entry& a, const Entry& b) { return rank(a) < rank(b); });
}

// the rows of a hash, queued once
template <class Row, size_t N, class Make>
void Queue(const Row (&rows)[N], uint64_t Row::* hash, uint64_t of, Make make) {
    const Row* end = std::end(rows) - 1;
    const Row* it = std::lower_bound(std::begin(rows), end, of, [&](const Row& r, uint64_t h) { return r.*hash < h; });
    if (it == end || it->*hash != of) return;
    std::function<void()> wake;
    {
        std::lock_guard lock(g_lock);
        if (!g_seen.insert(of).second) return;
        Entry e = make();
        for (; it != end && it->*hash == of; ++it) {
            e.row = uint32_t(it - rows);
            e.levels = it->levels;
            g_entries.push_back(e);
        }
        Sort();
        Count();
        wake = g_wake;
    }
    if (wake) wake();
}

FILE* RecordFile() {
    static FILE* f = [] {
        const char* e = std::getenv("SCPT_SHADER_LIST");
        return e && *e ? std::fopen(e, "a") : nullptr;
    }();
    return f;
}

}  // namespace

void OnVertexProgram(const std::vector<uint32_t>& program) {
    if (program.empty()) return;
    Queue(kPrograms, &ProgramRow::program, ProgramHash(program), [&] {
        return Entry{Entry::kProgram, 0, 0, std::make_shared<const std::vector<uint32_t>>(program), nullptr};
    });
}

void OnPixelShader(const uint32_t* def) {
    PixelKey k = Combiners(def);
    Queue(kCombiners, &CombinerRow::combiners, Hash(&k, sizeof(k)),
          [&] { return Entry{Entry::kCombiner, 0, 0, nullptr, std::make_shared<const PixelKey>(k)}; });
}

void OnFile(std::string_view path) {
    constexpr std::string_view kFolder = "\\LMaps\\";
    auto same = [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); };
    auto at = std::search(path.begin(), path.end(), kFolder.begin(), kFolder.end(), same);
    if (at == path.end()) return;
    std::string_view name = path.substr(size_t(at - path.begin()) + kFolder.size());
    name = name.substr(0, name.find('\\'));
    for (int i = 0; kLevels[i]; i++) {
        std::string_view level = kLevels[i];
        if (!std::equal(level.begin(), level.end(), name.begin(), name.end(), same)) continue;
        std::lock_guard lock(g_lock);
        if (g_level == i) return;
        g_level = i;
        Sort();
        Count();
        return;
    }
}

void Start(std::function<void()> wake) {
    std::lock_guard lock(g_lock);
    g_wake = std::move(wake);
    for (uint32_t i = 0; i + 1 < std::size(kFixed); i++) g_entries.push_back({Entry::kFixedFunction, i, kFixed[i].levels, nullptr, nullptr});
    for (uint32_t i = 0; i + 1 < std::size(kStages); i++) g_entries.push_back({Entry::kStage, i, kStages[i].levels, nullptr, nullptr});
    Sort();
    Count();
}

bool Waiting(bool own) { return (own ? g_waiting_own : g_waiting) != 0 && !g_stopped; }

bool Done() { return --g_taken == 0 && !Waiting(false); }

void Stop() {
    using namespace std::chrono;
    {
        std::lock_guard lock(g_lock);
        g_stopped = true;
    }
    // a build is some 100 ms on the Switch
    for (auto until = steady_clock::now() + seconds(1); g_taken != 0 && steady_clock::now() < until;)
        std::this_thread::sleep_for(milliseconds(5));
}

bool Take(Source& out, bool own) {
    Entry e;
    {
        std::lock_guard lock(g_lock);
        if (!Waiting(own)) return false;
        g_taken++;
        e = std::move(g_entries.front());
        if (static bool said = false; !said && g_level >= 0 && !Own(e)) {
            said = true;
            LOGI("shaders: all the list has for %s are built", kLevels[g_level]);
        }
        g_entries.pop_front();
        Count();
    }
    bool quad = false;
    out.vertex = e.kind == Entry::kProgram || e.kind == Entry::kFixedFunction;
    switch (e.kind) {
        case Entry::kProgram: {
            const ProgramRow& r = kPrograms[e.row];
            out.hlsl = VertexProgramHlsl(*e.program, r.regs, r.decode);
            quad = r.quad;
            break;
        }
        case Entry::kFixedFunction: {
            const FixedRow& r = kFixed[e.row];
            FixedKey f;
            f.light = r.light;
            f.types = r.types;
            std::copy(std::begin(r.tex), std::end(r.tex), f.tex);
            out.hlsl = FixedVertexHlsl(r.regs, r.pretransformed != 0, r.decode, f);
            quad = r.quad;
            break;
        }
        case Entry::kCombiner: {
            const CombinerRow& r = kCombiners[e.row];
            PixelKey k = *e.key;
            k.tex_modes = r.modes;
            for (int i = 0; i < 4; i++) k.tex[i] = Unpack(r.tex[i]);
            k.alphakill = r.alphakill;
            k.flat = r.flat;
            k.two_sided = r.two_sided;
            k.quad = r.quad;
            k.alphatest = r.alphatest;
            out.hlsl = PixelHlsl(k);
            break;
        }
        case Entry::kStage: {
            const StagesRow& r = kStages[e.row];
            PixelKey k;
            std::memset(&k, 0, sizeof(k));
            std::memcpy(k.ff, r.ff, sizeof(k.ff));
            for (int i = 0; i < 4; i++) k.tex[i] = Unpack(r.tex[i]);
            k.alphakill = r.alphakill;
            k.flat = r.flat;
            k.two_sided = r.two_sided;
            k.proj = r.proj;
            k.quad = r.quad;
            k.alphatest = r.alphatest;
            out.hlsl = PixelHlsl(k);
            break;
        }
    }
    // a pixel shader's HLSL follows its key's quad by itself
    if (quad) out.hlsl = QuadHlsl(std::move(out.hlsl));
    return true;
}

bool Recording() { return RecordFile() != nullptr; }

void RecordProgram(const std::vector<uint32_t>& program, uint16_t regs, uint64_t decode, bool quad) {
    std::fprintf(RecordFile(), "PROGRAM(0x%016llX, 0x%X, 0x%llX, %d)\n", (unsigned long long)ProgramHash(program), regs,
                 (unsigned long long)decode, quad);
    std::fflush(RecordFile());
}

void RecordFixed(uint16_t regs, bool pretransformed, uint64_t decode, bool quad, const FixedKey& f) {
    std::fprintf(RecordFile(), "FIXED(0x%X, %d, 0x%llX, %d, 0x%X, 0x%X, {0x%X, 0x%X, 0x%X, 0x%X})\n", regs,
                 pretransformed, (unsigned long long)decode, quad, f.light, f.types, f.tex[0], f.tex[1], f.tex[2],
                 f.tex[3]);
    std::fflush(RecordFile());
}

void RecordPixel(const PixelKey& k) {
    FILE* f = RecordFile();
    char tex[64];
    std::snprintf(tex, sizeof(tex), "{0x%X, 0x%X, 0x%X, 0x%X}", Pack(k.tex[0]), Pack(k.tex[1]), Pack(k.tex[2]),
                  Pack(k.tex[3]));
    if (k.programmable) {
        PixelKey c;
        std::memset(&c, 0, sizeof(c));
        CopyCombiners(k, c);
        std::fprintf(f, "COMBINERS(0x%016llX, 0x%X, %s, %u, %u, %u, %u, %u)\n",
                     (unsigned long long)Hash(&c, sizeof(c)), k.tex_modes, tex, k.alphakill, k.flat, k.two_sided, k.quad,
                     k.alphatest);
    } else {
        std::fprintf(f, "STAGES({");
        for (int i = 0; i < 4; i++) {
            std::fprintf(f, "%s{", i ? ", " : "");
            for (int j = 0; j < 9; j++) std::fprintf(f, "%s0x%X", j ? ", " : "", k.ff[i][j]);
            std::fprintf(f, "}");
        }
        std::fprintf(f, "}, %s, %u, %u, %u, %u, %u, %u)\n", tex, k.alphakill, k.flat, k.two_sided, k.proj, k.quad,
                     k.alphatest);
    }
    std::fflush(f);
}

}  // namespace gpu::shader_list
