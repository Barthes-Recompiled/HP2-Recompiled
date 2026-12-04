// The Direct3D 12 backend on a thread of its own. The title's render thread records each call with what the console
// takes at call time (state changes, resource headers, indices, rects) and goes on; vertex, texture and surface memory
// are read when the draw runs, as the console's GPU reads them after the call returns. The XDK's fences, busy checks
// and locks wait for that.
//
// xboxrecomp: smooth motion (fps_limit above the game's rate). The title advances a fixed step a frame at 59.94 Hz, so
// the render thread shows frames in between instead: it holds each frame's commands until its Present, draws the
// frame once (that pass also does the read-backs and late copies), then draws it again as often as the chosen rate
// allows until the next one comes, each draw's vertex shader constants and transforms blended from its matching draw
// in the frame before, alpha of the way for the moment the picture will be on screen (FirstPass, the timing notes
// above it), so the picture runs about a game frame behind and moves on smoothly. Draws are matched by shaders, textures, mesh, target, primitive and
// count (a draw left over by the same without the mesh: one written somewhere else each frame), among equals by the nearest constants, and a match that moved far more than the frame's other draws is
// another object of that mesh, not blended; a constant row that jumps (a camera cut) is not blended. The method
// is that of the Nightfire Windows port's in-between frames (native/action/runtime/lean/lean_interp.inc, MIT license,
// Copyright (c) 2026 Nightfire Windows Port contributors), written anew for this renderer. When the title waits on
// a command of the frame being held (a read-back, a fence, a busy resource it keeps polling) that frame is drawn at
// once as before and in-between frames start again after the next one. [SMOOTH] counts it all every 10 s.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <smmintrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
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

enum class Op : uint8_t { State, Draw, Clear, Copy, Present, Sync, RecordLate, Flush, Gamma, Occlusion };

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
struct Range {
    size_t off, len;
};
size_t At(const State& s, const void* p) { return size_t(static_cast<const uint8_t*>(p) - reinterpret_cast<const uint8_t*>(&s)); }
std::vector<Range> StateRanges() {
    static const State s;
    return {
        {At(s, &s.simple), At(s, &s.textures) - At(s, &s.simple)},
        {At(s, &s.index_buffer), At(s, &s.vs) - At(s, &s.index_buffer)},
        {At(s, &s.vsc), At(s, &s.rt) - At(s, &s.vsc)},
        {At(s, &s.scissor_count), At(s, &s.transforms) - At(s, &s.scissor_count)},
        {At(s, &s.transforms[2]), 2 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[16]), 4 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[256]), sizeof(s.transforms[0])},
        {At(s, &s.material), sizeof(State) - At(s, &s.material)},
    };
}

// equal bytes, 16 at a time: most of the state is compared on every draw
bool Same(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    __m128i diff = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16)
        diff = _mm_or_si128(diff, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i))));
    if (!_mm_testz_si128(diff, diff)) return false;
    return i == n || !std::memcmp(a + i, b + i, n - i);
}

using Clock = std::chrono::steady_clock;
uint64_t Ns(Clock::time_point t) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

// xboxrecomp debug: where a frame's time goes, read and cleared by hle_d3d8.cpp's [PERF] line: the title's waits on
// this thread by kind, this thread executing commands (Present apart: the swap chain's vsync and GPU wait), ns
std::atomic<uint64_t> g_wait_ns[6], g_exec_ns, g_present_ns, g_draws;
// the same for one frame, read and cleared at every Swap by hle_d3d8.cpp's [HITCH] line (a slow frame's breakdown)
std::atomic<uint64_t> g_hitch_wait_ns, g_hitch_exec_ns, g_hitch_present_ns;

// xboxrecomp: smooth motion, why frames were drawn at once instead of held (the title's waits and polls)
enum Direct { kDirectReadBack, kDirectResource, kDirectFence, kDirectFlush, kDirectCopy, kDirectBusy, kDirectPending,
              kDirectCount };
std::atomic<uint32_t> g_direct[kDirectCount];

bool Smooth() { return app::Get().fps_limit > 60; }

double QpcInv() {
    static const double inv = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / double(f.QuadPart);
    }();
    return inv;
}
double QpcS() {
    LARGE_INTEGER n;
    QueryPerformanceCounter(&n);
    return double(n.QuadPart) * QpcInv();
}

// a constant row (4 floats) of an in-between frame: b, the frame's own, blended from a, its matching draw's. A row
// that changes by more than half its size in a game frame is a cut or a teleport, not motion, and is not blended;
// rows below 1 in size always blend (values near zero change sign as they animate). After lean_interp.inc (MIT).
inline void BlendRow(const float* a, const float* b, float alpha, float* out) {
    float d = 0, m = 0;
    for (int k = 0; k < 4; k++) d += std::fabs(b[k] - a[k]), m += std::fabs(a[k]) + std::fabs(b[k]);
    if (m > 1.0f && d > 0.5f * m) {
        std::memcpy(out, b, 16);
        return;
    }
    for (int k = 0; k < 4; k++) out[k] = a[k] == b[k] ? b[k] : a[k] + (b[k] - a[k]) * alpha;
}

constexpr uint32_t kRows = 192;                       // State::vsc
constexpr uint32_t kBlendTransforms[] = {2, 3, 256};  // view, projection, world (fixed function)
constexpr uint32_t kXf = 3;

class Threaded final : public Backend {
public:
    explicit Threaded(std::unique_ptr<Backend> inner) : inner_(std::move(inner)), ranges_(StateRanges()) {
        ring_ = mem::AllocSystem(kHeaderRing, 64);
        cur_ = NewBatch();
        std::thread([this] { Run(); }).detach();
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
        for (uint32_t pal : s.palettes) Use(pal);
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
        Cmd c{Op::Present};
        c.a = pillarbox;
        c.s1 = front;
        c.s1.header = Header(front.header);
        int64_t grid = g_frame_grid_qpc.load();  // xboxrecomp: smooth motion, the time this frame's picture stands for
        c.data = Put(&grid, sizeof(grid));
        c.size = sizeof(grid);
        cur_->cmds.push_back(c);
        Use(front.header);
        uint64_t id = Submit();
        polls_ = 0;
        // the title records one frame while the one before it draws
        Wait(last_present_, WaitFor::Frame, nullptr);
        last_present_ = id;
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

    uint32_t Fence() override { return uint32_t(cur_->id); }
    bool FencePending(uint32_t fence) override {
        bool pending = fence > done_.load();
        if (pending) Polled(kDirectPending);
        return pending;
    }
    void WaitFence(uint32_t fence) override { Wait(fence, WaitFor::Fence, "fence"); }
    bool Busy(uint32_t resource) override {
        auto it = last_use_.find(resource);
        bool busy = it != last_use_.end() && it->second > done_.load();
        if (busy) Polled(kDirectBusy);
        return busy;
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
        Recent<HeaderCopy>& r = recent_headers_[(header >> 3) & 63];
        HeaderCopy& c = r.key == header ? *r.value : headers_[header];
        r = {header, &c};
        if (c.made && !std::memcmp(c.bytes, now, kHeaderBytes) && ring_pos_ - c.made < kHeaderRing / 2) return c.at;
        c.at = Scratch(now, kHeaderBytes);
        c.made = ring_pos_;
        std::memcpy(c.bytes, now, kHeaderBytes);
        return c.at;
    }

    // a field of the render thread's State, when it differs from what was sent
    void Delta(const void* field, const void* value, size_t n) {
        uint8_t* sent = reinterpret_cast<uint8_t*>(&sent_) + At(sent_, field);
        if (Same(sent, static_cast<const uint8_t*>(value), n)) return;
        std::memcpy(sent, value, n);
        uint32_t head[2] = {uint32_t(At(sent_, field)), uint32_t(n)};
        size_t at = cur_->bytes.size();
        cur_->bytes.resize(at + 8 + n);
        std::memcpy(cur_->bytes.data() + at, head, 8);
        std::memcpy(cur_->bytes.data() + at + 8, value, n);
    }

    // what changed since the last command, in 64 byte pieces
    void SendState(const State& s) {
        const uint8_t* now = reinterpret_cast<const uint8_t*>(&s);
        Cmd c{Op::State};
        size_t first = cur_->bytes.size();
        for (const Range& r : ranges_)
            for (size_t off = r.off, end = r.off + r.len; off < end; off += 64)
                Delta(reinterpret_cast<const uint8_t*>(&sent_) + off, now + off, std::min<size_t>(64, end - off));
        std::array<uint32_t, 4> textures;
        for (size_t i = 0; i < 4; i++) textures[i] = Header(s.textures[i]);
        Delta(&sent_.textures, &textures, sizeof(textures));
        std::array<uint32_t, 4> palettes;
        for (size_t i = 0; i < 4; i++) palettes[i] = Header(s.palettes[i]);
        Delta(&sent_.palettes, &palettes, sizeof(palettes));
        auto streams = s.streams;
        for (auto& st : streams) st.vb = Header(st.vb);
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
        Recent<uint64_t>& r = recent_uses_[(header >> 3) & 63];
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

    // xboxrecomp: smooth motion. A poll that keeps finding the GPU behind: a held frame would never come, draw it now
    void Polled(Direct why) {
        if (++polls_ == 64) Urgent(why);
    }
    void Urgent(Direct why) {
        g_direct[why]++;
        {
            std::lock_guard lock(m_);
            urgent_ = true;
        }
        cv_.notify_one();
    }

    void Wait(uint64_t id, WaitFor kind, const char* why) {
        if (!id || done_.load() >= id) return;
        if (id >= cur_->id) id = Submit();
        if (kind != WaitFor::Frame) {
            static const Direct kWhy[] = {kDirectReadBack, kDirectResource, kDirectFence, kDirectFlush, kDirectCopy};
            Urgent(kWhy[size_t(kind) < std::size(kWhy) ? size_t(kind) : 0]);
        }
        auto t = Clock::now();
        {
            std::unique_lock lock(m_);
            done_cv_.wait(lock, [&] { return done_.load() >= id; });
        }
        g_wait_ns[size_t(kind) % 6] += Ns(t);
        g_hitch_wait_ns += Ns(t);
        if (why) LOG_FIRST(32, "render thread: the title waited %.2f ms for a %s", Ns(t) / 1e6, why);
        static const char* const kKinds[] = {"read-back", "resource", "fence", "flush", "copy", "frame"};
        SlowGpu(Ns(t) / 1e6, "the title waited for the render thread (%s, batch %llu)",
                kKinds[size_t(kind) < std::size(kKinds) ? size_t(kind) : 0], (unsigned long long)id);
    }

    // xboxrecomp: smooth motion, on the render thread. A frame held whole: its batches, the state before and after
    // it, and each draw's matching key, vertex shader constants (kRows) and blended transforms (kXf)
    struct Frame {
        std::vector<Batch*> batches;
        State base, end;
        std::vector<uint64_t> keys;
        std::vector<uint64_t> kinds;  // the key without the mesh: how it is drawn, for a mesh whose memory moves
        std::vector<std::array<float, 4>> vsc;
        std::vector<std::array<float, 16>> xf;
        std::vector<int32_t> match;  // the matching draw in the frame before, -1 none
        double t = 0;                // the title's grid time it stands for (QPC, s)
        bool valid = false;
    };

    void Run() {
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"render");
        for (;;) {
            Batch* b = nullptr;
            bool replay = false, urgent = false;
            {
                std::unique_lock lock(m_);
                auto ready = [&] { return stop_ || !queue_.empty() || urgent_; };
                if (replay_on_) {
                    double wait = std::max(0.0, replay_at_ - QpcS());
                    replay = !cv_.wait_for(lock, std::chrono::duration<double>(wait), ready);
                } else {
                    cv_.wait(lock, ready);
                }
                if (!replay) {
                    if (queue_.empty() && stop_) break;
                    if (!queue_.empty()) {
                        b = queue_.front();
                        queue_.pop_front();
                    }
                    urgent = urgent_;
                    urgent_ = false;
                }
            }
            if (replay) {
                Replay();
                continue;
            }
            if (urgent) GoDirect();
            if (b) Take(b);
            SmoothStats();
        }
        std::lock_guard lock(m_);
        exited_ = true;
        done_cv_.notify_all();
    }

    // one command, timed for [PERF] / [SLOWGPU]
    void Timed(const Batch& b, const Cmd& c, uint32_t index) {
        auto t = Clock::now();
        Execute(b, c);
        uint64_t ns = Ns(t);
        (c.op == Op::Present ? g_present_ns : g_exec_ns) += ns;
        (c.op == Op::Present ? g_hitch_present_ns : g_hitch_exec_ns) += ns;
        // xboxrecomp debug: [SLOWGPU] the one command that held the frame up, and where in its batch
        static const char* const kOps[] = {"State", "Draw", "Clear", "Copy", "Present", "Sync", "RecordLate",
                                           "Flush", "Gamma", "Occlusion"};
        SlowGpu(double(ns) / 1e6, "render command %s (%u of %zu in batch %llu)",
                kOps[size_t(c.op) < std::size(kOps) ? size_t(c.op) : 0], index, b.cmds.size(),
                (unsigned long long)b.id);
        if (c.op == Op::Draw) g_draws++;
    }

    void Done(uint64_t id) {
        {
            std::lock_guard lock(m_);
            done_.store(id);
        }
        done_cv_.notify_all();
    }

    void Recycle(Batch* b) {
        b->cmds.clear();
        b->bytes.clear();
        b->vs.clear();
        b->ps.clear();
        std::lock_guard lock(m_);
        free_.push_back(b);
    }

    // xboxrecomp: a batch as it comes: run now, or held with its frame (smooth motion)
    void Take(Batch* b) {
        bool present = !b->cmds.empty() && b->cmds.back().op == Op::Present;
        if (!in_frame_) {
            in_frame_ = true;
            hold_ = Smooth() && !force_direct_;
            force_direct_ = false;
            if (!hold_) StopSmooth();
        }
        if (hold_) {
            held_.push_back(b);
            if (present) {
                FirstPass();
                in_frame_ = false;
            }
            return;
        }
        uint32_t index = 0;
        for (const Cmd& c : b->cmds) Timed(*b, c, index++);
        Done(b->id);
        Recycle(b);
        if (present) {
            in_frame_ = false;
            if (Smooth()) direct_frames_++;
        }
    }

    // the title waits on the GPU: the frame held so far is drawn now, and the rest of it as it comes
    void GoDirect() {
        if (!in_frame_) {
            force_direct_ = true;  // the batch waited on is still to come
            return;
        }
        if (!hold_) return;
        StopSmooth();
        for (Batch* h : held_) {
            uint32_t index = 0;
            for (const Cmd& c : h->cmds) Timed(*h, c, index++);
            Done(h->id);
            Recycle(h);
        }
        held_.clear();
        hold_ = false;
    }

    // in-between frames stop: the targets are about to hold a frame drawn as it came
    void StopSmooth() {
        replay_on_ = false;
        Release(prev_);
        Release(shown_);
    }
    void Release(Frame& f) {
        for (Batch* b : f.batches) Recycle(b);
        f.batches.clear();
        f.valid = false;
    }

    // the draws of a held frame without drawing them: their keys, constants and transforms
    void Record(Frame& f) {
        scratch_ = state_;
        f.keys.clear();
        f.kinds.clear();
        f.vsc.clear();
        f.xf.clear();
        const Cmd& last = f.batches.back()->cmds.back();
        uint32_t front = last.op == Op::Present ? last.s1.data : 0;
        for (Batch* b : f.batches) {
            for (const Cmd& c : b->cmds) {
                if (c.op == Op::State) {
                    ApplyState(scratch_, *b, c);
                } else if (c.op == Op::Draw) {
                    const State& s = scratch_;
                    uint64_t k = 1469598103934665603ull;
                    auto mix = [&](uint64_t v) { k = (k ^ v) * 1099511628211ull; };
                    mix(uint64_t(uintptr_t(s.vs.get())));
                    mix(uint64_t(uintptr_t(s.ps.get())));
                    mix(s.vs_handle);
                    for (uint32_t t : s.textures) mix(t ? kernel::R32(t + 4) : 0);  // the header copy's data
                    mix(s.rt.data && s.rt.data == front ? 1 : s.rt.data);         // the back buffers rotate
                    mix(s.zs.data);
                    mix(uint64_t(c.a) << 32 | c.c);
                    mix(c.d);
                    f.kinds.push_back(k);
                    // which mesh, not only how it is drawn: two doors with one texture and count are two draws
                    for (const auto& st : s.streams) mix(st.vb ? kernel::R32(st.vb + 4) : 0);
                    mix(uint64_t(c.b) << 32 | s.base_vertex);
                    mix(s.index_data);
                    f.keys.push_back(k);
                    f.vsc.insert(f.vsc.end(), s.vsc.begin(), s.vsc.end());
                    for (uint32_t x : kBlendTransforms) f.xf.push_back(s.transforms[x]);
                }
            }
        }
    }

    float Distance(const Frame& f, uint32_t i, const Frame& p, uint32_t j, float limit) const {
        const float* a = f.vsc[size_t(i) * kRows].data();
        const float* b = p.vsc[size_t(j) * kRows].data();
        float d = 0;
        for (uint32_t k = 0; k < kRows * 4 && d <= limit; k++) d += std::fabs(a[k] - b[k]);
        const float* x = f.xf[size_t(i) * kXf + 2].data();
        const float* y = p.xf[size_t(j) * kXf + 2].data();
        for (uint32_t k = 0; k < 16 && d <= limit; k++) d += std::fabs(x[k] - y[k]);
        return d;
    }

    // each draw of f with a draw of p of the same key (mesh included); then each draw left over with a leftover of p
    // drawn the same way (a mesh the title writes somewhere else each frame: Harry's hair). Then DropFar.
    void Match(Frame& f, const Frame& p) {
        const uint32_t n = uint32_t(f.keys.size()), m = uint32_t(p.keys.size());
        f.match.assign(n, -1);
        std::vector<uint8_t> used(m, 0);
        MatchBy(f, p, f.keys, p.keys, used);
        MatchBy(f, p, f.kinds, p.kinds, used);
        DropFar(f, p);
        for (int32_t x : f.match) (x >= 0 ? matched_ : unmatched_)++;
    }

    // the draws of f still unmatched with the unused draws of p of the same key: alone, that one; among many (every
    // tree of one kind), the unused one with the nearest constants in a window around its place. After
    // lean_interp.inc's interp_match (MIT).
    void MatchBy(Frame& f, const Frame& p, const std::vector<uint64_t>& fk, const std::vector<uint64_t>& pk,
                 std::vector<uint8_t>& used) {
        std::vector<std::pair<uint64_t, uint32_t>> a, b;
        for (uint32_t i = 0; i < uint32_t(fk.size()); i++)
            if (f.match[i] < 0) a.push_back({fk[i], i});
        for (uint32_t j = 0; j < uint32_t(pk.size()); j++)
            if (!used[j]) b.push_back({pk[j], j});
        const uint32_t n = uint32_t(a.size()), m = uint32_t(b.size());
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        for (uint32_t i = 0, j = 0; i < n && j < m;) {
            if (a[i].first < b[j].first) {
                i++;
                continue;
            }
            if (a[i].first > b[j].first) {
                j++;
                continue;
            }
            uint32_t i1 = i, j1 = j;
            while (i1 < n && a[i1].first == a[i].first) i1++;
            while (j1 < m && b[j1].first == b[j].first) j1++;
            uint32_t ga = i1 - i, gb = j1 - j;
            if (ga == 1 && gb == 1) {
                f.match[a[i].second] = int32_t(b[j].second);
                used[b[j].second] = 1;
            } else {
                for (uint32_t k = 0; k < ga; k++) {
                    uint32_t centre = uint32_t(uint64_t(k) * gb / ga), lo = centre > 32 ? centre - 32 : 0,
                             hi = std::min(centre + 33, gb);
                    int32_t best = -1;
                    float best_d = 3.4e38f;
                    uint32_t best_off = ~0u;
                    for (uint32_t q = lo; q < hi; q++) {
                        uint32_t bj = b[j + q].second;
                        if (used[bj]) continue;
                        float d = Distance(f, a[i + k].second, p, bj, best_d);
                        uint32_t off = q > centre ? q - centre : centre - q;
                        if (best < 0 || d < best_d || (d == best_d && off < best_off)) {
                            best = int32_t(bj);
                            best_d = d;
                            best_off = off;
                        }
                    }
                    if (best >= 0) {
                        f.match[a[i + k].second] = best;
                        used[size_t(best)] = 1;
                    }
                }
            }
            i = i1;
            j = j1;
        }
    }

    // a match whose constants and world transform moved, for their size, over four times as far as this frame's
    // usual draw that moved (the camera's own change, or the one object moving), and over 0.2 %, is another object of
    // the same mesh (the shelf beside it, the door across the room) and not this one a game frame before: blended,
    // it showed between the two and seemed to vanish and come back. Over 10 % is never one.
    void DropFar(Frame& f, const Frame& p) {
        const uint32_t n = uint32_t(f.keys.size());
        std::vector<float> rel(n, -1.0f), moved;
        for (uint32_t i = 0; i < n; i++) {
            int32_t j = f.match[i];
            if (j < 0) continue;
            const float* a = f.vsc[size_t(i) * kRows].data();
            const float* x = f.xf[size_t(i) * kXf + 2].data();
            float size = 0;
            for (uint32_t k = 0; k < kRows * 4; k++) size += std::fabs(a[k]);
            for (uint32_t k = 0; k < 16; k++) size += std::fabs(x[k]);
            rel[i] = size > 0 ? Distance(f, i, p, uint32_t(j), 3.4e38f) / size : 0.0f;
            if (rel[i] > 0) moved.push_back(rel[i]);
        }
        float usual = 0;
        if (!moved.empty()) {
            std::nth_element(moved.begin(), moved.begin() + moved.size() / 2, moved.end());
            usual = moved[moved.size() / 2];
        }
        const float limit = std::min(0.1f, std::max(4.0f * usual, 0.002f));
        for (uint32_t i = 0; i < n; i++)
            if (rel[i] > limit) f.match[i] = -1;
    }

    // a frame drawn: first, as it came (read-backs and late copies too), or again for an in-between frame; draws with
    // a match in p blended alpha of the way from it
    void Pass(Frame& f, const Frame* p, float alpha, bool first) {
        uint32_t di = 0;
        for (Batch* b : f.batches) {
            uint32_t index = 0;
            for (const Cmd& c : b->cmds) {
                index++;
                if (!first && (c.op == Op::Sync || c.op == Op::RecordLate || c.op == Op::Flush || c.op == Op::Gamma))
                    continue;
                if (c.op != Op::Draw) {
                    if (first) Timed(*b, c, index - 1);
                    else Execute(*b, c);
                    continue;
                }
                int32_t m = p && di < f.match.size() ? f.match[di] : -1;
                bool blend = m >= 0 && alpha != 1.0f;
                if (blend) {
                    const float* own = f.vsc[size_t(di) * kRows].data();
                    const float* was = p->vsc[size_t(m) * kRows].data();
                    for (uint32_t r = 0; r < kRows; r++) BlendRow(was + r * 4, own + r * 4, alpha, state_.vsc[r].data());
                    for (uint32_t x = 0; x < kXf; x++) {
                        const float* o = f.xf[size_t(di) * kXf + x].data();
                        const float* w = p->xf[size_t(m) * kXf + x].data();
                        float* out = state_.transforms[kBlendTransforms[x]].data();
                        for (uint32_t r = 0; r < 4; r++) BlendRow(w + r * 4, o + r * 4, alpha, out + r * 4);
                    }
                }
                inner_->BlendVertices(blend ? m : -1, alpha);
                if (first) Timed(*b, c, index - 1);
                else Execute(*b, c);
                if (blend) {  // the frame's own values back, for the deltas after it
                    std::memcpy(state_.vsc.data(), f.vsc[size_t(di) * kRows].data(), kRows * 16);
                    for (uint32_t x = 0; x < kXf; x++) state_.transforms[kBlendTransforms[x]] = f.xf[size_t(di) * kXf + x];
                }
                di++;
            }
            if (first) Done(b->id);
        }
    }

    // xboxrecomp: smooth motion timing. Each picture is drawn for the moment it will be on screen: with vsync, the
    // vblank after the last picture's (the refresh period from the window's monitor mode, refined by the swap chain's
    // pace); without, now. A frame stands for its place on the title's 59.94 Hz grid (hle_d3d8.cpp Pace stamps it),
    // not for when it reaches this thread, and the picture runs delay_ behind that grid: how late frames are first
    // shown, averaged. Around a frame that comes a little early or late, alpha runs past 0 or 1 (the same blend
    // extends the motion in a straight line) instead of holding the picture still.
    static constexpr float kAlphaMin = -0.5f, kAlphaMax = 1.5f;

    static double FrameStamp(const Frame& f) {
        const Batch& b = *f.batches.back();
        const Cmd& c = b.cmds.back();
        int64_t grid = 0;
        if (c.op == Op::Present && c.size == sizeof(grid)) std::memcpy(&grid, b.bytes.data() + c.data, sizeof(grid));
        return double(grid) * QpcInv();
    }

    // the window's monitor's refresh period, every 2 s (the window can move, the mode can change)
    void CheckRefresh(double now) {
        if (now - refresh_checked_ < 2.0) return;
        refresh_checked_ = now;
        HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTOPRIMARY);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!GetMonitorInfoW(mon, &mi) || !EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) ||
            dm.dmDisplayFrequency < 24)
            return;
        double mode = 1.0 / double(dm.dmDisplayFrequency);  // whole Hz: 143 for 143.98, refined in Shown
        mode_refresh_ = mode;
        if (std::fabs(refresh_ - mode) > 0.03 * mode) refresh_ = mode;
    }

    // with vsync: refresh periods between pictures for the chosen rate (unlocked, or a rate at or above the
    // monitor's: every vblank)
    int Every() const {
        uint32_t fps = app::Get().fps_limit;
        if (fps >= app::kFpsUnlocked || fps == 0) return 1;
        return std::max(1, int(std::lround(1.0 / (refresh_ * fps))));
    }

    // when a picture presented now will be on screen, n refresh periods after the last one at least
    double ShowTime(double now, int n) const {
        if (!app::Get().vsync) return now;
        const double r = refresh_;
        double d = presented_ > 0 ? presented_ + (std::floor(std::max(0.0, now - presented_) / r) + 1) * r : now + r;
        if (d < last_show_ + (n - 0.5) * r) d = last_show_ + n * r;
        return d;
    }

    float Alpha(double t, double show) const {
        return float(std::clamp((show - delay_ - t) / period_, double(kAlphaMin), double(kAlphaMax)));
    }

    // a picture went to the swap chain: the vsync pace, and when to draw the next one
    void Shown(double show) {
        const double now = QpcS();
        const bool vsync = app::Get().vsync;
        if (vsync && presented_ > 0) {
            double dt = now - presented_;
            if (dt > 0.8 * refresh_ && dt < 1.25 * refresh_) refresh_ += 0.05 * (dt - refresh_);
            // a picture slower to draw than a refresh is not the monitor's pace: stay by its mode's rate
            if (mode_refresh_ > 0) refresh_ = std::clamp(refresh_, mode_refresh_ * 0.99, mode_refresh_ * 1.01);
        }
        presented_ = now;
        last_show_ = show;
        shown_frames_++;
        if (vsync) {
            replay_at_ = show + (Every() - 2) * refresh_;  // drawn while the one before it waits for its vblank
        } else {
            uint32_t fps = app::Get().fps_limit;
            replay_at_ = now + (fps >= app::kFpsUnlocked || fps == 0 ? 0.0 : 1.0 / fps);
        }
    }

    // a held frame came whole: drawn once (with its read-backs and late copies), blended from the frame before as
    // its picture's moment asks, then in-between frames toward it
    void FirstPass() {
        Frame& f = spare_;
        f.batches.swap(held_);
        held_.clear();
        f.base = state_;
        Record(f);
        const bool blend = shown_.valid;
        if (blend) Match(f, shown_);
        else f.match.clear();
        f.t = FrameStamp(f);
        const double now = QpcS();
        if (f.t <= 0 || f.t > now + 0.1) f.t = now;  // no stamp: now
        if (shown_.valid && f.t < shown_.t + 0.003) f.t = shown_.t + period_;  // a present off the grid (a movie's)
        if (shown_.valid) {
            double dt = f.t - shown_.t;
            if (dt > 0.003 && dt < 0.1) period_ = dt;  // grid steps: 16.68 ms, shorter while a cutscene fast-forwards
        }
        CheckRefresh(now);
        const double show = ShowTime(now, 1);
        const double late = show - f.t;
        if (delay_ < 0) delay_ = late;
        float alpha = blend ? Alpha(f.t, show) : 1.0f;
        if (alpha < 0.0f || alpha > 1.0f) extrapolated_++;
        inner_->KeepVertices(Smooth() ? 1 : 0);
        Pass(f, blend ? &shown_ : nullptr, alpha, true);
        inner_->KeepVertices(0);
        if (late > 0 && late < 0.1) delay_ += 0.05 * (late - delay_);  // a load's long frame does not count
        f.end = state_;
        f.valid = true;
        Release(prev_);
        std::swap(prev_, shown_);
        std::swap(shown_, spare_);
        game_frames_++;
        Shown(show);
        replay_on_ = Smooth() && prev_.valid;
    }

    // an in-between frame: the newest frame again, blended from the frame before for the moment it will show
    void Replay() {
        if (!shown_.valid || !prev_.valid || !Smooth()) {
            replay_on_ = false;
            return;
        }
        const double now = QpcS();
        CheckRefresh(now);
        const double show = ShowTime(now, Every());
        const float alpha = Alpha(shown_.t, show);
        if (alpha >= kAlphaMax) {  // the next frame is late: the picture holds until it comes
            replay_on_ = false;
            holds_++;
            return;
        }
        if (alpha < 0.0f || alpha > 1.0f) extrapolated_++;
        state_ = shown_.base;
        inner_->KeepVertices(2);
        Pass(shown_, &prev_, alpha, false);
        inner_->KeepVertices(0);
        state_ = shown_.end;
        Shown(show);
    }

    // [SMOOTH] every 10 s while it is on
    void SmoothStats() {
        auto now = Clock::now();
        if (now - stats_t_ < std::chrono::seconds(10)) return;
        double el = std::chrono::duration<double>(now - stats_t_).count();
        stats_t_ = now;
        if (!game_frames_ && !direct_frames_) return;
        uint32_t d[kDirectCount];
        for (int i = 0; i < kDirectCount; i++) d[i] = g_direct[i].exchange(0);
        LOGI("[SMOOTH] refresh %.2f Hz, vsync %d, picture %.1f ms behind the title; held %u, extrapolated %u",
             1.0 / refresh_, int(app::Get().vsync), delay_ * 1000, holds_, extrapolated_);
        holds_ = extrapolated_ = 0;
        LOGI("[SMOOTH] %.1f game frames/s, %.1f shown/s, game frame %.2f ms, draws matched %.0f%%, frames drawn at once "
             "%u (title waited: read-back %u, resource %u, fence %u, flush %u, copy %u; kept polling: busy %u, fence %u)",
             game_frames_ / el, shown_frames_ / el, period_ * 1000,
             matched_ + unmatched_ ? 100.0 * double(matched_) / double(matched_ + unmatched_) : 0.0, direct_frames_,
             d[kDirectReadBack], d[kDirectResource], d[kDirectFence], d[kDirectFlush], d[kDirectCopy], d[kDirectBusy],
             d[kDirectPending]);
        game_frames_ = shown_frames_ = direct_frames_ = 0;
        matched_ = unmatched_ = 0;
    }

    static void ApplyState(State& st, const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        uint8_t* s = reinterpret_cast<uint8_t*>(&st);
        for (const uint8_t* p = data; p < data + c.size;) {
            uint32_t head[2];
            std::memcpy(head, p, 8);
            std::memcpy(s + head[0], p + 8, head[1]);
            p += 8 + head[1];
        }
        if (c.vs >= 0) st.vs = b.vs[size_t(c.vs)];
        if (c.ps >= 0) st.ps = b.ps[size_t(c.ps)];
    }

    void Execute(const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        switch (c.op) {
            case Op::State: ApplyState(state_, b, c); break;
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
    std::array<Recent<HeaderCopy>, 64> recent_headers_{};
    std::array<Recent<uint64_t>, 64> recent_uses_{};
    uint32_t ring_ = 0;
    uint64_t ring_pos_ = 0;
    Batch* cur_ = nullptr;
    State sent_;  // the state as the render thread will have it
    std::unordered_map<uint32_t, uint64_t> last_use_;
    std::unordered_set<uint32_t> written_;  // surfaces drawn since their last read-back, by data address
    uint64_t next_id_ = 0, last_present_ = 0;

    // the render thread
    State state_;

    // xboxrecomp: smooth motion, on the render thread (Frame above Run)
    Frame shown_, prev_, spare_;  // the newest whole frame, the one before it, the next one being made
    State scratch_;
    std::vector<Batch*> held_;
    bool in_frame_ = false, hold_ = false, force_direct_ = false, replay_on_ = false;
    Clock::time_point stats_t_ = Clock::now();
    double replay_at_ = 0;              // the next in-between frame is drawn (QPC, s)
    double period_ = 1001.0 / 60000.0;  // between game frames, s
    double delay_ = -1;                 // how far the picture runs behind the title's grid, s (-1 not yet known)
    double refresh_ = 1.0 / 60;         // the monitor's refresh period, s
    double mode_refresh_ = 0;           // the same from its display mode (whole Hz), s
    double last_show_ = 0, presented_ = 0, refresh_checked_ = 0;  // QPC, s
    uint32_t holds_ = 0, extrapolated_ = 0;
    uint32_t game_frames_ = 0, shown_frames_ = 0, direct_frames_ = 0;
    uint64_t matched_ = 0, unmatched_ = 0;
    bool urgent_ = false;  // under m_: the title waits on the GPU
    uint32_t polls_ = 0;   // the title's thread: Busy / FencePending found the GPU behind since its last Present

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

// xboxrecomp debug: the counters above in ms since the last call, cleared: title waits (read-back, resource, fence,
// flush, copy, frame), render thread executing, in Present; and the draws executed
extern "C" void hpcos_RenderStats(double out[8], uint64_t* draws) {
    for (int i = 0; i < 6; i++) out[i] = double(gpu::g_wait_ns[i].exchange(0)) / 1e6;
    out[6] = double(gpu::g_exec_ns.exchange(0)) / 1e6;
    out[7] = double(gpu::g_present_ns.exchange(0)) / 1e6;
    *draws = gpu::g_draws.exchange(0);
}

// xboxrecomp debug: the [HITCH] counters in ms since the last call, cleared: the title's waits on the render thread,
// the render thread executing commands, in Present
extern "C" void hpcos_HitchRenderStats(double out[3]) {
    out[0] = double(gpu::g_hitch_wait_ns.exchange(0)) / 1e6;
    out[1] = double(gpu::g_hitch_exec_ns.exchange(0)) / 1e6;
    out[2] = double(gpu::g_hitch_present_ns.exchange(0)) / 1e6;
}
