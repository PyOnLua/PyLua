// fiber_core_smoke.cpp — 阶段2 最小冒烟：FiberStackAllocator / ValueStack / FrameStack / FiberCore
#include "../src/vm/fiber_core.h"
#include "../src/vm/fiber_stack.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string_view>

using namespace pyl;

static bool fail(const char *msg) {
    std::fprintf(stderr, "fiber_core_smoke FAIL: %s\n", msg);
    return false;
}

int main() {
    // FiberCore 首成员必须是 GCObject（GC 固定地址对象布局）。
    static_assert(offsetof(FiberCore, h) == 0, "FiberCore GCObject header at offset 0");
    if (std::string_view(fiber_status_name(FB_NEW)) != "NEW" ||
        std::string_view(fiber_status_name(FB_DEAD)) != "DEAD")
        return fail("status names") ? 1 : 1;
    if (fiber_finished_status(FB_RUNNING) || !fiber_finished_status(FB_CANCELLED))
        return fail("finished status") ? 1 : 1;

    FiberStackAllocator alloc;
    FiberStack s = alloc.allocate(256 * 1024, 64 * 1024);
    if (!s.base || s.low >= s.high || s.reserve != 256 * 1024)
        return fail("stack allocate") ? 1 : 1;
    if (s.committed != 64 * 1024)
        return fail("stack initial commit") ? 1 : 1;
    if (!alloc.grow_commit(s, 128 * 1024) || s.committed != 128 * 1024)
        return fail("stack grow commit") ? 1 : 1;
    // 写入已提交的高端栈区，验证映射可写。
    volatile char *top = (volatile char *)(s.high - 16);
    *top = 7;
    if (*top != 7)
        return fail("stack top writable") ? 1 : 1;

    StackAllocatorStats st = alloc.stats();
    if (st.live_stacks != 1 || st.live_reserved_bytes != 256 * 1024 ||
        st.live_committed_bytes != 128 * 1024 || st.peak_live_stacks != 1)
        return fail("alloc stats live") ? 1 : 1;

    alloc.release(s);
    if (s.base != nullptr)
        return fail("release clears handle") ? 1 : 1;
    st = alloc.stats();
    if (st.cached_stacks != 1 || st.live_stacks != 0 || st.pooled_releases != 1)
        return fail("release pool stats") ? 1 : 1;

    FiberStack s2 = alloc.allocate(256 * 1024, 64 * 1024);
    st = alloc.stats();
    if (!s2.base || st.reuse_hits != 1 || st.live_stacks != 1 || st.cached_stacks != 0)
        return fail("stack reuse") ? 1 : 1;
    alloc.release(s2);
    alloc.trim();
    st = alloc.stats();
    if (st.cached_stacks != 0 || st.trimmed_stacks < 1 || st.live_stacks != 0)
        return fail("stack trim") ? 1 : 1;

    // ValueStack 基础
    ValueStack vs;
    vs_init(vs);
    if (!vs_reserve(vs, 100) || vs.size < 100)
        return fail("vs reserve") ? 1 : 1;
    vs.slots[0] = VAL_TRUE;
    vs.slots[3] = VAL_FALSE;
    vs.top = 4;
    vs_set_top(vs, 2);
    if (vs.top != 2 || vs.slots[3] != VAL_NONE || vs.slots[0] != VAL_TRUE)
        return fail("vs set_top clear dead") ? 1 : 1;
    vs_free(vs);
    if (vs.slots != nullptr || vs.size != 0)
        return fail("vs free") ? 1 : 1;

    // FrameStack 基础
    FrameStack fs;
    fs_init(fs);
    Frame *f0 = fs_push(fs);
    if (!f0 || fs.top_count != 1)
        return fail("fs push 0") ? 1 : 1;
    f0->base_slot = 7;
    f0->frame_top = 12;
    f0->flags = FRAME_INIT_RET;
    Frame *f1 = fs_push(fs);
    if (!f1 || fs.top_count != 2 || fs_current(fs) != f1)
        return fail("fs push 1") ? 1 : 1;
    if (!fs_reserve(fs, 100) || f0->base_slot != 7 || f1->proto != nullptr)
        return fail("fs reserve preserves") ? 1 : 1;
    fs_pop(fs);
    if (fs.top_count != 1 || fs_current(fs) != f0)
        return fail("fs pop restores") ? 1 : 1;
    fs_free(fs);
    if (fs.top_count != 0)
        return fail("fs free resets") ? 1 : 1;

    // FiberExecState / scheduling 默认值
    FiberExecState ex;
    if (ex.no_switch_depth != 0 || ex.closing != 0 || ex.config_version_seen != 0)
        return fail("exec state defaults") ? 1 : 1;
    FiberScheduling sched;
    if (sched.quantum == 0 || sched.quantum_left != sched.quantum)
        return fail("scheduling defaults") ? 1 : 1;

    std::printf("fiber_core_smoke PASS\n");
    return 0;
}
