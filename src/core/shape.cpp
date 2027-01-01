// shape.cpp — 对象布局 shape（hidden class，架构优化 §二.2 实施）。
//
// 模型：Shape 不可变、按 (parent, key) 结构共享、GC 对象。实例从类的空布局根出发，
// 每新增一个属性名产生一个子 shape（slot = 父 nslots），值存 Instance::slots[slot]。
// `Instance::attrs == nullptr && shape != nullptr` 为快速模式；一旦需要 `__dict__`/vars/
// 删除属性，物化成普通 Dict（单向，不再回退），随后全部走既有 attrs 路径。
//
// 生命周期：根 shape 由 Type::shape_root 持有；子 shape 由父的 edges 持有；实例的 shape
// 也被 gc_trav_instance 标记。GC 是 tracing，parent↔edge 环不成问题。
#include "../pyl.h"

namespace pyl {

namespace {
// 上限：超过即让调用方物化回 dict（防 shape 树/槽数组爆炸；正常类远低于此）。
constexpr uint32_t SHAPE_MAX_SLOTS = 32;
constexpr uint32_t SHAPE_MAX_EDGES = 64;
// 单实例物化（vars/delattr/__dict__）只退化该实例；同一类型累计超过阈值才整类切字典模式。
constexpr uint16_t SHAPE_MODEL_LIKE_THRESHOLD = 16;

Shape *shape_alloc(VM &vm, Shape *parent, Str *key, uint32_t slot, uint32_t nslots) {
    Shape *s = (Shape *)gc_alloc(vm, T_SHAPE, sizeof(Shape)); // gc_alloc 零初始化
    s->parent = parent;
    s->key = key;
    s->slot = slot;
    s->nslots = nslots;
    s->edges = nullptr;
    if (parent)
        gc_barrier(vm, (GCObject *)s, v_ptrv(parent));
    if (key)
        gc_barrier(vm, (GCObject *)s, v_ptrv(key));
    return s;
}
} // namespace

Shape *shape_root_for(VM &vm, Type *t) {
    if (t->shape_root)
        return t->shape_root;
    Shape *r = shape_alloc(vm, nullptr, nullptr, 0, 0);
    t->shape_root = r;
    gc_barrier(vm, (GCObject *)t, v_ptrv(r)); // Type → Shape 首建边
    return r;
}

// 转移/共享：base 已有该键的边则复用；否则新建子 shape + 边。
// 返回 nullptr = 超过槽数/边数上限，调用方应物化回字典模式。
Shape *shape_child(VM &vm, Shape *base, Str *key, uint32_t *slot_out) {
    if (base->nslots >= SHAPE_MAX_SLOTS)
        return nullptr;
    uint32_t ne = 0;
    for (ShapeEdge *e = base->edges; e; e = e->next, ne++) {
        if (e->key == key || (e->key && key && str_eq(e->key, key))) {
            *slot_out = e->child->slot;
            return e->child;
        }
    }
    if (ne >= SHAPE_MAX_EDGES)
        return nullptr;
    // 先建 GC 对象，再分配边节点（分配不触发 GC；中途 OOM 时未挂边的 shape 可被回收）
    Shape *c = shape_alloc(vm, base, key, base->nslots, base->nslots + 1);
    ShapeEdge *e = (ShapeEdge *)gc_block_alloc_checked(vm, sizeof(ShapeEdge));
    gc_payload_add(vm, sizeof(ShapeEdge));
    e->key = key;
    e->child = c;
    e->next = base->edges;
    base->edges = e;
    gc_barrier(vm, (GCObject *)base, v_ptrv(c));
    gc_barrier(vm, (GCObject *)base, v_ptrv(key));
    *slot_out = c->slot;
    return c;
}

int32_t shape_find_slot(Shape *s, Str *name) {
    for (; s && s->key; s = s->parent)
        if (s->key == name || str_eq(s->key, name))
            return (int32_t)s->slot;
    return -1;
}

// 快速模式 → 字典模式（幂等）。按 shape 链（新→旧）反转物化，保住插入序。
void pyl_inst_materialize(VM &vm, Value obj) {
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE)
        return;
    Instance *in = (Instance *)v_ptr(obj);
    if (in->attrs)
        return;
    // 运行期升级（§5.2）：单实例物化（__dict__/vars()/动态名/超限）只退化该实例；
    // 累计超过 SHAPE_MODEL_LIKE_THRESHOLD 后该类型后续实例才切字典模式。
    if (in->type->shape_mat_count < UINT16_MAX)
        in->type->shape_mat_count++;
    if (in->type->shape_mat_count >= SHAPE_MODEL_LIKE_THRESHOLD)
        in->type->vm_flags |= TF_MODEL_LIKE;
    Dict *d = pyl_new_dict(vm);
    if (in->shape) {
        Shape *chain[SHAPE_MAX_SLOTS] = {};
        uint32_t n = 0;
        for (Shape *s = in->shape; s && s->key && n < SHAPE_MAX_SLOTS; s = s->parent)
            chain[n++] = s;
        for (uint32_t i = n; i > 0; i--) {
            Shape *s = chain[i - 1];
            Value v = (in->slots && s->slot < inst_cap(in)) ? in->slots[s->slot] : VAL_UNDEF;
            if (v != VAL_UNDEF)
                dict_set_str_internal(vm, ::pyl::root_arg(vm, d), s->key, v); // nokeep: 纯字符串键插入，不跑用户代码、不是 GC 点
        }
    }
    if (in->slots && !inst_slots_inline(in)) { // 内联槽随对象本体，不单独释放
        gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
        gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
    }
    in->slots = nullptr;
    inst_set_cap(in, 0);
    in->shape = nullptr;
    in->attrs = d;
    gc_barrier(vm, (GCObject *)in, v_ptrv(d));
    in->attrs_version++;
}

} // namespace pyl
