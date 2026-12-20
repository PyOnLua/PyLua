// fiber_core.cpp — ValueStack / FrameStack 基础管理（阶段2）

#include "fiber_core.h"

#include <cstdlib>
#include <cstring>

namespace pyl {

void vs_init(ValueStack &vs) {
    vs.slots = nullptr;
    vs.size = 0;
    vs.top = 0;
    vs.dead_wm = 0;
    vs.os_reserved = 0;
}

bool vs_reserve(ValueStack &vs, uint32_t need) {
    if (need <= vs.size)
        return true;
    uint32_t nsz = vs.size ? vs.size : 64;
    while (nsz < need) {
        if (nsz > (1u << 30))
            return false;
        nsz <<= 1;
    }
    Value *ns = (Value *)std::realloc(vs.slots, (size_t)nsz * sizeof(Value));
    if (!ns)
        return false;
    for (uint32_t i = vs.size; i < nsz; ++i)
        ns[i] = VAL_NONE;
    vs.slots = ns;
    vs.size = nsz;
    if (vs.dead_wm < vs.size)
        vs.dead_wm = vs.size;
    return true;
}

void vs_set_top(ValueStack &vs, uint32_t new_top) {
    if (new_top > vs.size)
        new_top = vs.size;
    // 清死区（前向 top 下降时），保持 VAL_NONE 不变式。
    for (uint32_t i = new_top; i < vs.top && i < vs.size; ++i)
        vs.slots[i] = VAL_NONE;
    vs.top = new_top;
    if (vs.dead_wm > vs.size)
        vs.dead_wm = vs.size;
}

void vs_free(ValueStack &vs) {
    if (vs.slots)
        std::free(vs.slots);
    vs_init(vs);
}

void fs_init(FrameStack &fs) {
    frame_stack_init(fs);
}

bool fs_reserve(FrameStack &fs, uint32_t need) {
    (void)fs;
    (void)need;
    return true; // 分页稳定栈按需扩页，无需连续预留
}

void fs_free(FrameStack &fs) {
    FramePage *p = fs.top;
    while (p) {
        FramePage *prev = p->prev;
        std::free(p);
        p = prev;
    }
    if (fs.spare) {
        std::free(fs.spare);
        fs.spare = nullptr;
    }
    fs.top = nullptr;
    fs.cur = &fs.base;
    fs.top_count = 0;
    fs.base = Frame{};
}

Frame *fs_push(FrameStack &fs) {
    if (fs.top && fs.top->used < FRAME_PAGE_CAP) {
        Frame *f = &fs.top->frames[fs.top->used++];
        *f = Frame{};
        fs.cur = f;
        fs.top_count++;
        return f;
    }
    FramePage *p = (FramePage *)std::calloc(1, sizeof(FramePage));
    if (!p)
        return nullptr;
    p->prev = fs.top;
    p->used = 1;
    fs.top = p;
    fs.cur = &p->frames[0];
    fs.top_count++;
    return fs.cur;
}

void fs_pop(FrameStack &fs) {
    if (!fs.top || !fs.top->used)
        return;
    Frame *topf = &fs.top->frames[fs.top->used - 1];
    *topf = Frame{};
    fs.top->used--;
    if (fs.top_count)
        fs.top_count--;
    if (fs.top->used == 0) {
        FramePage *p = fs.top;
        fs.top = p->prev;
        std::free(p);
    }
    fs.cur = (fs.top && fs.top->used) ? &fs.top->frames[fs.top->used - 1] : &fs.base;
}

} // namespace pyl
