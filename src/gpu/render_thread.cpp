// The Direct3D 12 backend on a thread of its own. The title's render thread records each call with what the console
// takes at call time (state changes, resource headers, indices, rects) and goes on; vertex, texture and surface memory
// are read when the draw runs, as the console's GPU reads them after the call returns. The XDK's fences, busy checks
// and locks wait for that.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>

#include "port/port.h"
#endif
#ifdef __SSE4_1__
#include <smmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace gpu {

namespace {

// commands handed over at once, so the render thread keeps close behind and a wait is short
constexpr uint32_t kBatchCommands = 64;

// resource headers the render thread reads: common, data, lock, format, size
constexpr uint32_t kHeaderBytes = 20, kHeaderSlot = 32;
constexpr uint32_t kHeaderRing = 1u << 20;  // guest memory for header copies; a copy is renewed after half a ring

enum class WaitFor : uint8_t { ReadBack, Resource, Fence, Flush, Copy, Frame, Count };

enum class Op : uint8_t {
    State, Draw, Clear, Copy, Present, Sync, RecordLate, Flush, Gamma, Occlusion, FilterShadows, ApplyShadows,
    Visibility
};

struct Cmd {
    Op op;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    float f = 0;
    uint32_t data = 0, size = 0;  // bytes in Batch::bytes
    int32_t vs = -1, ps = -1;     // index in Batch::vs / ps: the shader changed
    Surface s1, s2;
};

struct Batch {
    uint64_t id = 0;
    std::vector<Cmd> cmds;
    std::vector<uint8_t> bytes;
    std::vector<std::shared_ptr<VertexShader>> vs;
    std::vector<std::shared_ptr<PixelShader>> ps;
};

// the plain data in State, around its shader pointers and the resource headers (sent as copies); of the transforms only
// view, projection, texture and world are drawn with
// what marks a range's writes (state.h): none, compared on every draw
enum class Mark : uint8_t { None, Vsc, Transforms };
struct Range {
    size_t off, len;
    Mark mark = Mark::None;
};
size_t At(const State& s, const void* p) { return size_t(static_cast<const uint8_t*>(p) - reinterpret_cast<const uint8_t*>(&s)); }
std::vector<Range> StateRanges() {
    static const State s;
    return {
        // of the simple states only what the backend reads: blend, depth, stencil and shade mode, then the pixel
        // shader constants
        {At(s, &s.simple[kMAlphaTestEnable >> 2]), kMDepthOffset + 4 - kMAlphaTestEnable},
        {At(s, &s.simple[kMPsConstant0 >> 2]), kMPsAlphaOutputs - kMPsConstant0},
        {At(s, &s.simple[kMPsFinalConstant0 >> 2]), kMPsFinalConstant1 + 4 - kMPsFinalConstant0},
        {At(s, &s.rs), At(s, &s.textures) - At(s, &s.rs)},
        {At(s, &s.index_buffer), At(s, &s.vs) - At(s, &s.index_buffer)},
        {At(s, &s.vsc), sizeof(s.vsc), Mark::Vsc},
        {At(s, &s.psc), At(s, &s.rt) - At(s, &s.psc)},
        {At(s, &s.scissor_count), At(s, &s.transforms) - At(s, &s.scissor_count)},
        {At(s, &s.transforms[2]), 2 * sizeof(s.transforms[0]), Mark::Transforms},
        {At(s, &s.transforms[16]), 4 * sizeof(s.transforms[0]), Mark::Transforms},
        {At(s, &s.transforms[256]), sizeof(s.transforms[0]), Mark::Transforms},
        {At(s, &s.material), sizeof(State) - At(s, &s.material)},
    };
}

// equal bytes, 64 at a time without an early way out: nearly all of the state is compared on every draw and nearly all
// of it is as it was. Inlined, and asked once for a block of pieces: a call for each 64 byte piece, with its answer
// moved out of the vector registers, was a twelfth of the title's thread where Chaos Theory draws 1900 times a frame.
inline bool Same(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
#if defined(__SSE4_1__)
    auto x = [&](size_t at) {
        return _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + at)),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + at)));
    };
    __m128i diff = _mm_setzero_si128();
    for (; i + 64 <= n; i += 64)
        diff = _mm_or_si128(diff, _mm_or_si128(_mm_or_si128(x(i), x(i + 16)), _mm_or_si128(x(i + 32), x(i + 48))));
    for (; i + 16 <= n; i += 16) diff = _mm_or_si128(diff, x(i));
    if (!_mm_testz_si128(diff, diff)) return false;
#elif defined(__aarch64__)
    auto x = [&](size_t at) { return veorq_u8(vld1q_u8(a + at), vld1q_u8(b + at)); };
    uint8x16_t diff = vdupq_n_u8(0);
    for (; i + 64 <= n; i += 64)
        diff = vorrq_u8(diff, vorrq_u8(vorrq_u8(x(i), x(i + 16)), vorrq_u8(x(i + 32), x(i + 48))));
    for (; i + 16 <= n; i += 16) diff = vorrq_u8(diff, x(i));
    if (vmaxvq_u8(diff)) return false;
#endif
    for (; i + 4 <= n; i += 4) {
        uint32_t u, v;
        std::memcpy(&u, a + i, 4);
        std::memcpy(&v, b + i, 4);
        if (u != v) return false;
    }
    for (; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

using Clock = std::chrono::steady_clock;
uint64_t Ns(Clock::time_point t) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

class Threaded final : public Backend {
public:
    explicit Threaded(std::unique_ptr<Backend> inner) : inner_(std::move(inner)), ranges_(StateRanges()) {
        ring_ = mem::AllocSystem(kHeaderRing, 64);
        cur_ = NewBatch();
#ifdef _WIN32
        std::thread([this] { Run(); }).detach();
#else
        // shader translation (glslang, SPIRV-Cross) and the driver's compiler run here and nest deep: libnx's
        // default thread stack is too small for them
        constexpr size_t kStack = 4u << 20;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, kStack);
        pthread_t t;
        pthread_create(&t, &attr, [](void* self) -> void* {
            port::ThreadStarted();
            static_cast<Threaded*>(self)->Run();
            return nullptr;
        }, this);
        pthread_detach(t);
        pthread_attr_destroy(&attr);
#endif
    }
    ~Threaded() override {
        {
            std::lock_guard lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        std::unique_lock lock(m_);
        // at exit the worker may be gone mid-batch: then the inner backend is left, not freed under it
        if (!done_cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return exited_; })) (void)inner_.release();
    }

    bool Init(uint32_t width, uint32_t height) override { return inner_->Init(width, height); }

    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        SendState(s);
        Cmd c{Op::Draw};
        c.a = prim;
        c.b = start;
        c.c = count;
        if (indices) {
            c.d = 1;
            c.data = Put(indices, size_t(count) * 2);
        }
        cur_->cmds.push_back(c);
        for (uint32_t tex : s.textures) Use(tex);
        for (const auto& st : s.streams) Use(st.vb);
        Use(s.rt.header);
        Use(s.zs.header);
        Written(s.rt);
        if (cur_->cmds.size() >= kBatchCommands) Submit();
    }

    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) override {
        SendState(s);
        Cmd c{Op::Clear};
        c.a = count;
        c.b = flags;
        c.c = color;
        c.d = stencil;
        c.f = z;
        if (count && rects) {
            c.data = Put(rects, size_t(count) * 16);
            c.size = count * 16;
        }
        cur_->cmds.push_back(c);
        Use(s.rt.header);
        Use(s.zs.header);
        if (flags & kClearTarget) Written(s.rt);
    }

    // rects and points are taken now; the copy itself, CPU or GPU, runs in order like the console's
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points) override {
        Cmd c{Op::Copy};
        c.a = count;
        c.b = count && src_rects ? Scratch(kernel::HostPtr(src_rects), count * 16) : 0;
        c.c = count && dst_points ? Scratch(kernel::HostPtr(dst_points), count * 8) : 0;
        c.s1 = src;
        c.s1.header = Header(src.header);
        c.s2 = dst;
        c.s2.header = Header(dst.header);
        cur_->cmds.push_back(c);
        Use(src.header);
        Use(dst.header);
        Written(dst);
    }

    void Present(const Surface& front, bool pillarbox) override {
#ifndef _WIN32
        // the thread that shows the frames is the one the frame rate waits on
        port::TakeCore(2);
#endif
        Cmd c{Op::Present};
        c.a = pillarbox;
        c.s1 = front;
        c.s1.header = Header(front.header);
        cur_->cmds.push_back(c);
        Use(front.header);
        uint64_t id = Submit();
        // the title records one frame while the one before it draws, on the GPU too: a GPU bound frame rate then paces
        // the game like a frame rate cap, and the frame times the game measures match the frames shown
        Wait(last_present_, WaitFor::Frame, nullptr);
        auto gpu = Clock::now();
        if (presents_) inner_->WaitGpuFrame(presents_ - 1);
        gpu_wait_ns_ += Ns(gpu);
        presents_++;
        last_present_ = id;
        Report();
    }

    // every 10 s where a frame's time goes: the title's own work (recompiled code) is what is left of the wall clock
    // after its waits; the render thread's busy share is its time in the backend, Present (the swap) on its own
    void Report() {
        uint64_t wall = Ns(report_t_);
        if (wall < 10'000'000'000ull) return;
        uint64_t frames = std::max<uint64_t>(1, presents_ - report_presents_);
        uint64_t waited = gpu_wait_ns_;
        for (uint64_t w : wait_ns_) waited += w;
        auto pc = [&](uint64_t ns) { return double(ns) * 100.0 / double(wall); };
        LOGR("frame time: %.1f ms a frame; the title works %.0f%%, waits for the last frame %.0f%%, the GPU %.0f%%, "
             "read-backs %.0f%%, flushes %.0f%%; the render thread is busy %.0f%%, presenting %.0f%%",
             double(wall) / 1e6 / double(frames), pc(wall > waited ? wall - waited : 0),
             pc(wait_ns_[size_t(WaitFor::Frame)]), pc(gpu_wait_ns_), pc(wait_ns_[size_t(WaitFor::ReadBack)]),
             pc(wait_ns_[size_t(WaitFor::Flush)] + wait_ns_[size_t(WaitFor::Fence)] +
                wait_ns_[size_t(WaitFor::Resource)] + wait_ns_[size_t(WaitFor::Copy)]),
             pc(busy_ns_.exchange(0)), pc(present_ns_.exchange(0)));
        static const char* const kOpNames[kOps] = {"state", "draw", "clear", "copy", "present", "sync", "record late",
                                                   "flush", "gamma", "occlusion", "filter shadows", "apply shadows",
                                                   "visibility"};
        char line[512];
        int n = 0;
        for (size_t i = 0; i < kOps; i++) {
            uint64_t w = op_ns_[i].exchange(0);
            if (w >= 1'000'000 && n < int(sizeof(line)) - 64)
                n += std::snprintf(line + n, sizeof(line) - size_t(n), " %s %.1f", kOpNames[i],
                                   double(w) / 1e6 / double(frames));
        }
        LOGR("render thread: ms a frame by command:%s; on a CPU %.1f ms of them", n ? line : " none",
             double(busy_cpu_ns_.exchange(0)) / 1e6 / double(frames));
        LOGR("state: vsc pieces compared %llu, skipped %llu; transforms ranges skipped %llu",
             (unsigned long long)vsc_pieces_[1], (unsigned long long)vsc_pieces_[0],
             (unsigned long long)transforms_skipped_);
        vsc_pieces_ = {};
        transforms_skipped_ = 0;
        wait_ns_ = {};
        gpu_wait_ns_ = 0;
        report_presents_ = presents_;
        report_t_ = Clock::now();
    }

    void Sync(uint32_t data, uint32_t) override { ReadBack(data, false); }

    void SyncLate(uint32_t data) override {
        if (!inner_->DeliverLate(data)) {
            LOG_FIRST(16, "render thread: no finished copy of %08X for a NOOVERWRITE lock, reading it back now", data);
            written_.insert(data);
            ReadBack(data, true);
        }
        Cmd c{Op::RecordLate};
        c.a = data;
        cur_->cmds.push_back(c);
    }

    void Flush() override {
        cur_->cmds.push_back(Cmd{Op::Flush});
        Wait(Submit(), WaitFor::Flush, "flush");
    }

    void SetGamma(const uint8_t* ramp) override {
        Cmd c{Op::Gamma};
        c.data = Put(ramp, 768);
        cur_->cmds.push_back(c);
    }

    void Occlusion(const State& s, const float p[kOcclusionParams]) override {
        SendState(s);
        Cmd c{Op::Occlusion};
        c.data = Put(p, kOcclusionParams * sizeof(float));
        cur_->cmds.push_back(c);
        Use(s.rt.header);
        Use(s.zs.header);
        Written(s.rt);
    }

    void FilterShadows(const State& s, const float p[kShadowFilterParams]) override {
        SendState(s);
        Cmd c{Op::FilterShadows};
        c.data = Put(p, kShadowFilterParams * sizeof(float));
        cur_->cmds.push_back(c);
        Use(s.rt.header);
        Use(s.zs.header);
    }

    void ApplyShadows(const State& s) override {
        SendState(s);
        cur_->cmds.push_back(Cmd{Op::ApplyShadows});
        Use(s.rt.header);
        Written(s.rt);
    }

    // a = 0 begin, 1 end with b the report
    void BeginVisibility() override { cur_->cmds.push_back(Cmd{Op::Visibility, 0}); }
    void EndVisibility(uint32_t report) override { cur_->cmds.push_back(Cmd{Op::Visibility, 1, report}); }

    uint32_t Fence() override { return uint32_t(cur_->id); }
    bool FencePending(uint32_t fence) override { return fence > done_.load(); }
    void WaitFence(uint32_t fence) override { Wait(fence, WaitFor::Fence, "fence"); }
    bool Busy(uint32_t resource) override {
        auto it = last_use_.find(resource);
        return it != last_use_.end() && it->second > done_.load();
    }
    void WaitResource(uint32_t resource) override {
        auto it = last_use_.find(resource);
        if (it != last_use_.end()) Wait(it->second, WaitFor::Resource, "resource");
    }

private:
    Batch* NewBatch() {
        Batch* b;
        {
            std::lock_guard lock(m_);
            if (free_.empty()) {
                b = new Batch;
            } else {
                b = free_.back();
                free_.pop_back();
            }
        }
        b->id = ++next_id_;
        return b;
    }

    uint32_t Put(const void* p, size_t n) {
        size_t at = (cur_->bytes.size() + 3) & ~size_t(3);
        cur_->bytes.resize(at + n);
        std::memcpy(cur_->bytes.data() + at, p, n);
        return uint32_t(at);
    }

    void ReadBack(uint32_t data, bool) {
        // only surfaces the GPU wrote since the last read-back hold anything newer than guest memory
        if (!written_.erase(data)) return;
        Cmd c{Op::Sync};
        c.a = data;
        cur_->cmds.push_back(c);
        Wait(Submit(), WaitFor::ReadBack, "read-back");
    }

    // bytes the render thread reads through a guest address, in the header ring
    uint32_t Scratch(const void* p, uint32_t n) {
        uint32_t size = (n + kHeaderSlot - 1) & ~(kHeaderSlot - 1);
        if (ring_pos_ % kHeaderRing + size > kHeaderRing) ring_pos_ += kHeaderRing - ring_pos_ % kHeaderRing;
        uint32_t at = ring_ + uint32_t(ring_pos_ % kHeaderRing);
        ring_pos_ += size;
        std::memcpy(kernel::HostPtr(at), p, n);
        return at;
    }

    // A header as it is now. The console's push buffer takes a texture's format and address, and a surface's or vertex
    // buffer's address, when they are set; the title points the same header elsewhere before the GPU gets there.
    uint32_t Header(uint32_t header) {
        if (!header || !ring_) return header;
        // vertex buffer, index buffer and palette headers are 12 bytes: reading 20 can run off the end of the heap
        const uint32_t type = kernel::R32(header) & 0x70000;
        uint8_t now[kHeaderBytes] = {};
        std::memcpy(now, kernel::HostPtr(header), type < 0x20000 || type == 0x30000 ? 12 : kHeaderBytes);
        Recent<HeaderCopy>& r = recent_headers_[RecentSlot(header)];
        HeaderCopy& c = r.key == header ? *r.value : headers_[header];
        r = {header, &c};
        if (c.made && Same(c.bytes, now, kHeaderBytes) && ring_pos_ - c.made < kHeaderRing / 2) return c.at;
        c.at = Scratch(now, kHeaderBytes);
        c.made = ring_pos_;
        std::memcpy(c.bytes, now, kHeaderBytes);
        return c.at;
    }

    // a field of the render thread's State, when it differs from what was sent; whether it did
    bool Delta(const void* field, const void* value, size_t n) {
        uint8_t* sent = reinterpret_cast<uint8_t*>(&sent_) + At(sent_, field);
        if (Same(sent, static_cast<const uint8_t*>(value), n)) return false;
        std::memcpy(sent, value, n);
        uint32_t head[2] = {uint32_t(At(sent_, field)), uint32_t(n)};
        size_t at = cur_->bytes.size();
        cur_->bytes.resize(at + 8 + n);
        std::memcpy(cur_->bytes.data() + at, head, 8);
        std::memcpy(cur_->bytes.data() + at + 8, value, n);
        return true;
    }

    // what changed since the last command, in 64 byte pieces; those of a block that is as it was are not looked at
    static constexpr size_t kBlock = 256;
    void SendState(const State& s) {
        const uint8_t* now = reinterpret_cast<const uint8_t*>(&s);
        Cmd c{Op::State};
        size_t first = cur_->bytes.size();
        // The transforms go uncompared while no write was marked, and of the vertex shader constants only the 64
        // byte pieces holding a register marked are compared: two check builds found every change marked, and the
        // marked are a tenth of the constants' pieces.
        const size_t vsc_at = At(s, &s.vsc);
        const size_t vsc_lo = vsc_at + size_t(g_vsc_lo) * 16, vsc_hi = vsc_at + size_t(g_vsc_hi) * 16;
        for (const Range& r : ranges_) {
            if (r.mark == Mark::Transforms && g_transform_writes == transforms_seen_) {
                transforms_skipped_++;
                continue;
            }
            const uint8_t* sent = reinterpret_cast<const uint8_t*>(&sent_);
            size_t off = r.off, end = r.off + r.len;
            if (r.mark == Mark::Vsc) {
                // the pieces holding a marked register, compared one by one: most of them did change
                size_t pieces = (r.len + 63) / 64, lo = pieces, hi = pieces;
                if (vsc_lo < vsc_hi) lo = (vsc_lo - r.off) / 64, hi = std::min(pieces, (vsc_hi - r.off + 63) / 64);
                vsc_pieces_[1] += hi - lo;
                vsc_pieces_[0] += pieces - (hi - lo);
                for (size_t i = lo; i < hi; i++) {
                    size_t at = r.off + i * 64;
                    Delta(sent + at, now + at, std::min<size_t>(64, end - at));
                }
                continue;
            }
            for (; off < end; off += kBlock) {
                size_t n = std::min(kBlock, end - off);
                if (Same(sent + off, now + off, n)) continue;
                for (size_t at = off; at < off + n; at += 64)
                    Delta(sent + at, now + at, std::min<size_t>(64, off + n - at));
            }
        }
        transforms_seen_ = g_transform_writes;
        g_vsc_lo = 192;
        g_vsc_hi = 0;
        std::array<uint32_t, 4> textures;
        for (size_t i = 0; i < 4; i++) textures[i] = s.textures[i] ? Header(s.textures[i]) : 0;
        Delta(&sent_.textures, &textures, sizeof(textures));
        auto streams = s.streams;
        for (auto& st : streams)
            if (st.vb) st.vb = Header(st.vb);
        Delta(&sent_.streams, &streams, sizeof(streams));
        Surface rt = s.rt, zs = s.zs;
        rt.header = Header(rt.header);
        zs.header = Header(zs.header);
        Delta(&sent_.rt, &rt, sizeof(rt));
        Delta(&sent_.zs, &zs, sizeof(zs));
        if (s.vs.get() != sent_.vs.get()) {
            sent_.vs = s.vs;
            c.vs = int32_t(cur_->vs.size());
            cur_->vs.push_back(s.vs);
        }
        if (s.ps.get() != sent_.ps.get()) {
            sent_.ps = s.ps;
            c.ps = int32_t(cur_->ps.size());
            cur_->ps.push_back(s.ps);
        }
        if (cur_->bytes.size() == first && c.vs < 0 && c.ps < 0) return;
        c.data = uint32_t(first);
        c.size = uint32_t(cur_->bytes.size() - first);
        cur_->cmds.push_back(c);
    }

    // resources by guest header: the batch that last read them
    void Use(uint32_t header) {
        if (!header) return;
        Recent<uint64_t>& r = recent_uses_[RecentSlot(header)];
        if (r.key != header) r = {header, &last_use_[header]};
        *r.value = cur_->id;
    }
    void Written(const Surface& s) {
        if (s.header) written_.insert(mem::VirtualFromPhysical(s.data));
    }

    uint64_t Submit() {
        uint64_t id = cur_->id;
        {
            std::lock_guard lock(m_);
            queue_.push_back(cur_);
        }
        cv_.notify_one();
        cur_ = NewBatch();
        return id;
    }

    void Wait(uint64_t id, WaitFor what, const char* why) {
        if (!id || done_.load() >= id) return;
        if (id >= cur_->id) id = Submit();
        auto t = Clock::now();
        {
            std::unique_lock lock(m_);
            done_cv_.wait(lock, [&] { return done_.load() >= id; });
        }
        wait_ns_[size_t(what)] += Ns(t);
        if (why) LOG_FIRST(32, "render thread: the title waited %.2f ms for a %s", Ns(t) / 1e6, why);
    }

    void Run() {
#ifdef _WIN32
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"render");
#else
        port::NameThread("render");
        port::TakeCore(1);
#endif
        for (;;) {
            Batch* b;
            {
                std::unique_lock lock(m_);
                cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) break;
                b = queue_.front();
                queue_.pop_front();
            }
            // the time on a CPU for the batch, not each command: on the Switch it is a system call, and two of them
            // around each of 3000 commands a frame were 6% of the render thread
            auto busy = Clock::now();
            uint64_t cpu = CpuNs();
            for (const Cmd& c : b->cmds) {
                auto t = Clock::now();
                Execute(*b, c);
                uint64_t ns = Ns(t);
                op_ns_[size_t(c.op)] += ns;
                if (c.op == Op::Present) present_ns_ += ns;
            }
            busy_ns_ += Ns(busy);
            if (cpu) busy_cpu_ns_ += CpuNs() - cpu;
            uint64_t id = b->id;
            b->cmds.clear();
            b->bytes.clear();
            b->vs.clear();
            b->ps.clear();
            {
                std::lock_guard lock(m_);
                free_.push_back(b);
                done_.store(id);
            }
            done_cv_.notify_all();
        }
        std::lock_guard lock(m_);
        exited_ = true;
        done_cv_.notify_all();
    }

    void Execute(const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        switch (c.op) {
            case Op::State: {
                uint8_t* s = reinterpret_cast<uint8_t*>(&state_);
                for (const uint8_t* p = data; p < data + c.size;) {
                    uint32_t head[2];
                    std::memcpy(head, p, 8);
                    std::memcpy(s + head[0], p + 8, head[1]);
                    p += 8 + head[1];
                }
                if (c.vs >= 0) state_.vs = b.vs[size_t(c.vs)];
                if (c.ps >= 0) state_.ps = b.ps[size_t(c.ps)];
                break;
            }
            case Op::Draw: inner_->Draw(state_, c.a, c.b, c.c, c.d ? data : nullptr); break;
            case Op::Clear: inner_->Clear(state_, c.a, c.size ? data : nullptr, c.b, c.c, c.f, c.d); break;
            case Op::Copy: inner_->Copy(c.s1, c.s2, c.a, c.b, c.c); break;
            case Op::Present: inner_->Present(c.s1, c.a != 0); break;
            case Op::Sync: inner_->Sync(c.a, 0); break;
            case Op::RecordLate: inner_->RecordLate(c.a); break;
            case Op::Flush: inner_->Flush(); break;
            case Op::Gamma: inner_->SetGamma(data); break;
            case Op::Occlusion: {
                float p[kOcclusionParams];
                std::memcpy(p, data, sizeof(p));
                inner_->Occlusion(state_, p);
                break;
            }
            case Op::FilterShadows: {
                float p[kShadowFilterParams];
                std::memcpy(p, data, sizeof(p));
                inner_->FilterShadows(state_, p);
                break;
            }
            case Op::ApplyShadows: inner_->ApplyShadows(state_); break;
            case Op::Visibility:
                if (c.a) inner_->EndVisibility(c.b);
                else inner_->BeginVisibility();
                break;
        }
    }

    std::unique_ptr<Backend> inner_;
    std::vector<Range> ranges_;

    // the title's thread
    struct HeaderCopy {
        uint32_t at = 0;
        uint64_t made = 0;  // ring_pos_ after it was written
        uint8_t bytes[kHeaderBytes];
    };
    std::unordered_map<uint32_t, HeaderCopy> headers_;
    // the last few lookups, in front of the maps (their elements stay put)
    template <typename T>
    struct Recent {
        uint32_t key = 0;
        T* value = nullptr;
    };
    // (as many as a large scene has headers: with 64 the vertex buffers of a frame pushed each other out)
    static constexpr uint32_t kRecent = 2048;
    static uint32_t RecentSlot(uint32_t header) { return (header >> 3 ^ header >> 14) & (kRecent - 1); }
    std::array<Recent<HeaderCopy>, kRecent> recent_headers_{};
    std::array<Recent<uint64_t>, kRecent> recent_uses_{};
    uint32_t ring_ = 0;
    uint64_t ring_pos_ = 0;
    Batch* cur_ = nullptr;
    State sent_;  // the state as the render thread will have it
    std::unordered_map<uint32_t, uint64_t> last_use_;
    std::unordered_set<uint32_t> written_;  // surfaces drawn since their last read-back, by data address
    uint64_t next_id_ = 0, last_present_ = 0;
    uint64_t presents_ = 0;
    std::array<uint64_t, size_t(WaitFor::Count)> wait_ns_{};
    uint64_t gpu_wait_ns_ = 0, report_presents_ = 0;
    Clock::time_point report_t_ = Clock::now();
    std::atomic<uint64_t> busy_ns_{0}, present_ns_{0};
    // each command kind's wall time
    static constexpr size_t kOps = size_t(Op::Visibility) + 1;
    std::array<std::atomic<uint64_t>, kOps> op_ns_{};
    // the title's: the transforms' mark (state.h) at the last hand-over; the vertex shader constants' 64 byte pieces
    // skipped and compared, and the transform ranges skipped
    uint32_t transforms_seen_ = ~0u;  // no hand-over yet: the first compares them
    std::array<uint64_t, 2> vsc_pieces_{};
    uint64_t transforms_skipped_ = 0;
    std::atomic<uint64_t> busy_cpu_ns_{0};  // the batches' time on a CPU: set against busy_ns_, the rest is blocked
    static uint64_t CpuNs() {
#ifdef _WIN32
        return 0;
#else
        return port::ThreadCpuNs();
#endif
    }

    // the render thread
    State state_;

    std::mutex m_;
    std::condition_variable cv_, done_cv_;
    std::deque<Batch*> queue_;
    std::vector<Batch*> free_;
    std::atomic<uint64_t> done_{0};
    bool stop_ = false, exited_ = false;
};

}  // namespace

std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner) { return std::make_unique<Threaded>(std::move(inner)); }

}  // namespace gpu
