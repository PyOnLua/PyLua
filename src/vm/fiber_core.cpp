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
    fs.frames = nullptr;
    fs.size = 0;
    fs.top = 0;
}

bool fs_reserve(FrameStack &fs, uint32_t need) {
    if (need <= fs.size)
        return true;
    uint32_t nsz = fs.size ? fs.size : 32;
    while (nsz < need) {
        if (nsz > (1u << 30))
            return false;
        nsz <<= 1;
    }
    Frame *nf = (Frame *)std::realloc(fs.frames, (size_t)nsz * sizeof(Frame));
    if (!nf)
        return false;
    for (uint32_t i = fs.size; i < nsz; ++i)
        nf[i] = Frame{};
    fs.frames = nf;
    fs.size = nsz;
    return true;
}

void fs_free(FrameStack &fs) {
    if (fs.frames)
        std::free(fs.frames);
    fs_init(fs);
}

Frame *fs_push(FrameStack &fs) {
    if (!fs_reserve(fs, fs.top + 1))
        return nullptr;
    Frame *f = &fs.frames[fs.top++];
    *f = Frame{};
    return f;
}

void fs_pop(FrameStack &fs) {
    if (!fs.top)
        return;
    fs.top--;
    fs.frames[fs.top] = Frame{};
}

} // namespace pyl
