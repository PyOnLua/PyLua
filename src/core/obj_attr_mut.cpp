// obj_attr_mut.cpp — pyl_setattr / pyl_delattr、Shape 转移与原生文档旁表
#include "object_internal.h"

namespace pyl {

void pyl_inst_setattr_generic(VM &vm, Value obj, Str *name, Value v) {
    Root<Instance> robj(vm, (Instance *)v_ptr(obj)); // typed 根：探测里的 __eq__ 可能触发 GC
    Root<Value> lpv(RootLocalTag{}, vm, v);          // 值也跨 type_find_attr / property setter 重入（早于全部使用点）
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    auto IN = [&]() -> Instance * {
        NoGCGuard nogc(vm);
        return robj.raw(nogc); // 每次从根槽重读最新地址
    };
    Instance *in = IN();
    if (attrs_name_traceback(name) || attrs_name_dict(name))
        pyl_discard_lazy_traceback(vm, in); // 显式覆盖/替换 __traceback__/__dict__ 丢弃惰性帧
    if (descr_readonly_field(vm, in->type->payload_kind, name))
        pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of '%s' objects is not writable", name->data,
                  in->type->name ? in->type->name->data : "?");
    // 数据描述符优先（P4 统一：property/classmethod/staticmethod 与脚本描述符同一协议；
    // 原生 property setter 的文案由 m_prop_du_set 承接）。目标经 Type.descr_cache 直取。
    {
        Value descr, gfn, sfn, dfn;
        uint32_t dk;
        if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
            if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
                if (dk & TF_HAS_SET) {
                    if (v_is_ptr(descr) && v_ptr(descr)->tt == T_WRAPPER &&
                        ((Wrapper *)v_ptr(descr))->kind == W_PROPERTY) {
                        Root<Value> pd(vm, descr);
                        Wrapper *w = (Wrapper *)v_ptr(pd.get());
                        if (w->b != VAL_NONE) { // 原生 property setter 直调
                            Root<Value> pset(vm, w->b);
                            Value args[2] = {robj.value(), lpv.get()};
                            pyl_call(vm, pset.get(), args, 2);
                            return;
                        }
                    }
                    if (sfn == VAL_UNDEF)
                        descr_set_call(vm, descr, robj.value(), lpv.get());
                    else
                        pyl_descr_set_call_fn(vm, descr, sfn, robj.value(), lpv.get());
                    return;
                }
                pyl_error(vm, EXC_ATTRIBUTE, "__set__");
            }
            // 非数据描述符（只有 __get__）：按普通实例属性写
        }
        in = IN(); // cache_get 可能刷新名字驻留/搬迁实例
        name = NAME();
        v = lpv.get();
    }
    if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
        pyl_error(vm, EXC_TYPE, "__class__ assignment is not supported");
    }
    // __dict__ 赋值：整体替换属性字典（须真 dict——引擎 Instance.attrs 是裸 Dict*，dict 子类实例
    // 不收，CPython 收——记入已知偏差）。替换后旧字典独立存活（CPython 同）
    if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "__dict__ must be set to a dictionary, not a '%s'", pyl_type_name(vm, v));
        // shape 快速模式：丢弃槽布局，整体换成给定字典（CPython：旧字典独立存活）
        if (in->slots && !inst_slots_inline(in)) {
            gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
            gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
        }
        in->slots = nullptr;
        inst_set_cap(in, 0);
        in->shape = nullptr;
        in->attrs = (Dict *)v_ptr(v);
        gc_barrier(vm, (GCObject *)in, v);
        in->attrs_version++; // 形状变化：迭代器/IC 失效
        return;
    }
    // shape 快速模式（item 2）：已在布局中 → 直写槽；新键 → 转移 + 扩容。
    // 超限（shape.cpp 的槽/边上限）则物化回字典模式，继续走下方既有路径。
    // TF_MODEL_LIKE 类型（声明式模型/数据描述符类）直接走字典模式，不建 shape。
    if (!in->attrs && !vm.gc.shape_off && !(in->type->vm_flags & TF_MODEL_LIKE)) {
        Shape *base = in->shape ? in->shape : shape_root_for(vm, in->type);
        int32_t sl = shape_find_slot(base, name);
        if (sl < 0) {
            uint32_t nslot = 0;
            Shape *child = shape_child(vm, base, name, &nslot);
            if (!child) {
                Value ov = robj.value();
                pyl_inst_materialize(vm, ov); // 超限：物化（幂等），随后走字典路径
                in = (Instance *)v_ptr(ov);
            } else {
                if (child->nslots > inst_cap(in) || !in->slots) {
                    inst_slots_reserve(vm, in, child->nslots);
                }
                in->shape = child;                             // 扩容成功后才提交布局（OOM 时实例保持原状）
                gc_barrier(vm, (GCObject *)in, v_ptrv(child)); // 🔴 OLD 实例 → 幼年 shape：minor 记忆集
                sl = (int32_t)nslot;
                in->attrs_version++;
            }
        }
        if (!in->attrs) { // 仍是快速模式
            in->slots[sl] = v;
            in->attrs_version++; // 内容/形状变化：kind2 值缓存失效（与 dict->version 同义）
            gc_barrier_chunk(vm, (GCObject *)in, (uint32_t)sl >> 6, v); // 仅标该槽所在脏块
            return;
        }
    }
    // 运行期升级为 TF_MODEL_LIKE 的既有 shape 实例：先按布局物化（保住已有值），再走字典路径。
    if (!in->attrs && in->shape && (in->type->vm_flags & TF_MODEL_LIKE)) {
        pyl_inst_materialize(vm, robj.value());
        in = IN();
    }
    // attrs 是裸 Dict*：dict_find_index_str_internal 只按 str 键探测、不跑用户代码。仍 pin 住
    // 探测时的字典，探测后复核仍是同一字典/同一条目（防御：旧实现拿旧下标直接写 in->attrs，
    // 字典若已不是原先那个，新字典可能 entries==nullptr）；变化则重试或走原子 set。
    for (uint32_t tries = 0; tries < 64; tries++) {
        in = IN();
        name = NAME();
        v = lpv.get();
        if (!in->attrs) {
            in->attrs = pyl_new_dict(vm);
            // 首建边无屏障——OLD 实例惰性建表（如 self.cache={}）时新生 dict下轮 minor 无人标记即被回收
            gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
        }
        Dict *d0 = in->attrs;
        Root<Value> pd(vm, v_ptrv(d0));
        int32_t ei = dict_find_index_str_internal(vm, ::pyl::root_arg(vm, d0), name);
        in = IN();
        name = NAME();
        v = lpv.get();
        Dict *dnow = (Dict *)v_ptr(pd.get()); // 探测期间 attrs 字典也可能被搬迁
        if (in->attrs != dnow)
            continue; // __eq__ 期间 __dict__ 被替换：以新字典重试
        if (ei >= 0 && (uint32_t)ei < dnow->esize && dnow->entries[ei].k == v_ptrv(name)) {
            dnow->entries[ei].v = v;
            dnow->version++;
            // 🔴holder 须为直接容器 attrs dict：记忆集重扫traverse_obj(holder)
            gc_barrier_chunk(vm, (GCObject *)dnow, (uint32_t)ei >> 6, v); // 仅标该条目所在脏块
            return;
        }
        dict_set_str_internal(vm, ::pyl::root_arg(vm, dnow), name, v);
        in = IN();
        dnow = (Dict *)v_ptr(pd.get());
        if (in->attrs == dnow) {
            in->attrs_version++; // 形状变化（新键插入）：IC/迭代器失效
            return;
        }
    }
    pyl_error(vm, EXC_RUNTIME, "instance attributes mutated during setattr");
}

// 实例 setattro 钩子的绑定规约（CPython slot_tp_setattro：查到的特殊方法先过描述符
// __get__，再以 (name[, value]) 调）：函数/内建函数绑 self；classmethod 绑类；
// staticmethod 解包；property 以 getter(self) 的产物为被调体；其余可调用对象（无
// __get__ 形态）不前置 self——CPython 同。
static Value bind_setattro_hook(VM &vm, Value obj, Handle<Instance> hin, Value hook) {
    Root<Instance> in(vm, hin.value());
    Root<Value> phook(vm, hook);
    if (!v_is_ptr(phook.get()))
        return phook.get();
    uint32_t dk = pyl_descr_kind(vm, phook.get());
    if (dk & TF_HAS_GET) {
        Value out, exc;
        int rc = descr_get_call(vm, phook.get(), obj, v_ptrv(in->type), &out, &exc);
        if (rc > 0)
            return out;
        if (rc < 0)
            pyl_throw(vm, exc);
    }
    if (dk)
        return phook.get(); // 数据描述符无 __get__：被调体即对象本身
    switch (v_ptr(phook.get())->tt) {
    case T_FUNCTION:
    case T_NATIVE:
        return bind_method(vm, obj, phook.get());
    default:
        return phook.get();
    }
}

void pyl_setattr(VM &vm, Value obj, Str *name, Value v) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_setattr.obj");
    PYL_APICHECK_VALUE(vm, v, "pyl_setattr.v");
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_FRAME) {
            if (mon_frame_setattr(vm, (FrameObj *)o, name, v))
                return;
            pyl_error(vm, EXC_ATTRIBUTE, "'frame' object attribute '%s' is read-only", name->data);
        }
        if (o->tt == T_DECCTX) {
            dec_ctx_setattr(vm, (DecCtx *)o, name, v);
            return;
        }
        if (o->tt == T_SLICE) { // start / stop / step 只读 getset（CPython 同文案）；其余名落尾部报错
            if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
                str_eq(name, pyl_str_c(vm, "step")))
                pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
        }
        if (o->tt == T_INSTANCE) {
            Instance *in = (Instance *)o;
            // 实例级 __setattr__（CPython slot_tp_setattro 写侧）：按 hook_epoch 缓存 O(1) 判定。
            if (pyl_type_has_custom_setattr(vm, in->type)) {
                Root<Value> lpname(vm, pname.get()); // bind_setattro_hook 可跑用户 __get__/GC（M20）
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__setattr__"), &owner);
                if (owner && owner != vm.object_type) {
                    Root<Value> lpv(RootLocalTag{}, vm, v);
                    Value bound_hook = bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook);
                    Value args[2] = {lpname.get(), lpv.get()};
                    pyl_call(vm, bound_hook, args, 2); // 返回值忽略；pyl_call 入口即挂根，nopin
                    return;
                }
            }
            if (in->type->payload_kind == PK_DEFAULTDICT && str_eq(name, pyl_str_c(vm, "default_factory"))) {
                pyl_defaultdict_set_factory(vm, obj, v);
                return;
            }
            pyl_inst_setattr_generic(vm, obj, NAME(), v);
            return;
        }
        if (o->tt == T_DEFAULTDICT) {
            if (str_eq(name, pyl_str_c(vm, "default_factory"))) {
                pyl_defaultdict_set_factory(vm, obj, v);
                return;
            }
        }
        if (o->tt == T_DEQUE) {
            if (str_eq(name, pyl_str_c(vm, "maxlen")))
                pyl_error(vm, EXC_ATTRIBUTE, "attribute 'maxlen' of 'deque' objects is not writable");
        }
        if (o->tt == T_FUNCTION) { // 函数属性：槽位属性进 slots，其余进 attrs（= __dict__）
            Str *fn_attr = NAME();
            if (dunder_name(fn_attr, 7) &&
                (str_eq(fn_attr, pyl_str_c(vm, "__code__")) || str_eq(fn_attr, pyl_str_c(vm, "__closure__")) ||
                 str_eq(fn_attr, pyl_str_c(vm, "__globals__"))))
                pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'function' objects is not writable", NAME()->data);
            if (dunder_name(fn_attr, 9) && str_eq(fn_attr, pyl_rstr(vm, RID_CLASS))) {
                if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
                    pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
                pyl_error(vm, EXC_TYPE, "__class__ assignment is not supported");
            }
            // dict_set_str_internal 只按 str 键探测/落位，不跑用户代码；Root 保留为防御（函数不跨裸指针缓存）。
            Root<Value> pfn(vm, obj);
            Function *fn = (Function *)v_ptr(pfn.get());
            Dict **slotp = func_slot_attr(vm, NAME()) ? &fn->slots : &fn->attrs;
            if (!*slotp) {
                *slotp = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(*slotp)); // 首建边屏障（同实例 attrs 的 B2）
            }
            dict_set_str_internal(vm, ::pyl::root_arg(vm, *slotp), NAME(), v);
            name = NAME();
            if (str_eq(name, pyl_str_c(vm, "__annotations__"))) { // 赋值即缓存；__annotate__ 置 None（CPython 同）
                Function *fn2 = (Function *)v_ptr(pfn.get());     // 防御性重取（dict_set_str_internal 不重入）
                dict_set_str_internal(vm, ::pyl::root_arg(vm, fn2->slots), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            }
            return;
        }
        if (o->tt == T_MODULE) {
            Module *m = (Module *)o;
            if (!m->globals) {
                m->globals = pyl_new_dict(vm);
                gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals));
            }
            dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), NAME(), v);
            name = NAME();
            if (str_eq(name, pyl_str_c(vm, "__annotations__"))) // 赋值即缓存；__annotate__ 置 None（CPython 同）
                dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            return;
        }
        if (o->tt == T_PLUGIN) {
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            Root<Value> pval(vm, v); // 值可搬：钩子返回后回落到属性字典时须取搬迁后地址
            char tn_buf[128];
            snprintf(tn_buf, sizeof(tn_buf), "%s",
                     hk && hk->type_name ? hk->type_name : (po->type && po->type->name ? po->type->name->data : "plugin"));
            bool attrs_ok = plugin_allows_attrs(hk);
            if (hk && hk->setattr) {
                int rc = pyl_ext_hook_setattr(vm, po, NAME(), pval.get());
                name = NAME();
                if (rc == 0)
                    return;
                if (!(rc == -1 && attrs_ok)) // -1 = 回落脚本属性字典（仅 ALLOW_ATTRS）
                    pyl_error(vm, EXC_ATTRIBUTE, "cannot set attribute '%s' on '%s' object", name->data, tn_buf);
            }
            // 无钩子（或钩子回落）且允许属性 → 宿主托管的属性字典；否则保持 v4 只读
            if (!attrs_ok)
                pyl_error(vm, EXC_ATTRIBUTE, "'%s' object does not support attribute assignment", tn_buf);
            if (!po->attrs) {
                po->attrs = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(po->attrs)); // 首建边屏障
            }
            dict_set_str_internal(vm, ::pyl::root_arg(vm, po->attrs), NAME(), pval.get());
            return;
        }
        if (o->tt == T_TYPE) {
            // 元类覆盖了 __setattr__
            Type *meta = ((Type *)o)->meta ? ((Type *)o)->meta : vm.prim_types[PK_TYPE];
            if (meta != vm.prim_types[PK_TYPE]) {
                Root<Value> pval(RootLocalTag{}, vm, v);
                Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__setattr__"));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value sargs[3] = {obj, pname.get(), pval.get()};
                    pyl_call(vm, f, sargs, 3); // 返回值忽略（CPython：__setattr__ 的返回值被丢弃）
                    return;
                }
                type_setattr_default(vm, obj, NAME(), pval.get());
                return;
            }
            type_setattr_default(vm, obj, NAME(), v);
            return;
        }
    }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, obj), NAME()->data);
}

// 实例通用属性删（__dict__ 清空 / __class__ 与 property 拦截 / attrs 落表）——
// object.__delattr__ 与类型 MRO 上无自定义 __delattr__ 时的公共落点。
void pyl_inst_delattr_generic(VM &vm, Value obj, Str *name) {
    Root<Instance> robj(vm, (Instance *)v_ptr(obj));
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    auto IN = [&]() -> Instance * {
        NoGCGuard nogc(vm);
        return robj.raw(nogc);
    };
    Instance *in = IN();
    if (attrs_name_traceback(name) && pyl_has_lazy_traceback(in)) {
        // 删除 __traceback__：先物化再走正常删属性（保持“异常捕获后该属性存在”语义）。
        pyl_materialize_lazy_traceback(vm, robj.value());
        in = IN();
        name = NAME();
    } else if (attrs_name_dict(name)) {
        pyl_discard_lazy_traceback(vm, in); // 删除/替换 __dict__ 丢弃未物化惰性帧
    }
    if (descr_readonly_field(vm, in->type->payload_kind, name))
        pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute '%s' of '%s' objects", name->data,
                  in->type->name ? in->type->name->data : "?");
    // __dict__：换新空属性字典（旧字典独立存活——CPython 同）
    if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (in->slots && !inst_slots_inline(in)) {
            gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
            gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
        }
        in->slots = nullptr;
        inst_set_cap(in, 0);
        in->shape = nullptr;
        in->attrs = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
        in->attrs_version++; // 形状变化：IC/迭代器失效
        return;
    }
    if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)))
        pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
    // 数据描述符删除（P4 统一：property/脚本描述符同一协议）：__delete__ 优先；
    // 数据描述符无 __delete__ 不可删（只有 __set__ 亦然——CPython object.__delattr__ 同律）。
    {
        Value descr, gfn, sfn, dfn;
        uint32_t dk;
        if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
            if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
                if (dk & TF_HAS_DELETE) {
                    if (dfn == VAL_UNDEF)
                        descr_del_call(vm, descr, robj.value());
                    else
                        descr_del_call_fn(vm, descr, dfn, robj.value());
                    return;
                }
                pyl_error(vm, EXC_ATTRIBUTE, "__delete__");
            }
        }
        in = IN(); // cache_get 可能刷新名字驻留/搬迁实例
        name = NAME();
    }
    // 同 setattr：generic attrs 的 __eq__ 可替换 __dict__；pin 住探测字典并复核。
    // shape 快速模式的删除一律先物化（删除是冷路径；复用字典删除的完整语义）。
    if (!in->attrs && in->shape)
        pyl_inst_materialize(vm, robj.value());
    for (uint32_t tries = 0; tries < 64; tries++) {
        in = IN();
        name = NAME();
        if (!in->attrs)
            break;
        Dict *d0 = in->attrs;
        Root<Value> pd(vm, v_ptrv(d0));
        bool deleted = dict_del_str_internal(vm, ::pyl::root_arg(vm, d0), name);
        in = IN();
        name = NAME();
        d0 = (Dict *)v_ptr(pd.get());
        if (in->attrs != d0)
            continue;
        if (deleted) {
            in->attrs_version++; // 形状变化（删除）：IC/迭代器失效
            return;
        }
        break;
    }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, robj.value()), NAME()->data);
}

// 属性删除的兜底入口：实例（__delattr__ 分派 / 通用删）、类对象（问元类）、函数与模块的
// 属性字典（自内建 delattr 迁入——object.__delattr__ 同用此路）。
void pyl_delattr(VM &vm, Value obj, Str *name) {
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_SLICE) { // 同 set 侧：start / stop / step 只读 getset（CPython 同文案）
            if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
                str_eq(name, pyl_str_c(vm, "step")))
                pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
        }
        if (o->tt == T_INSTANCE) {
            Instance *in = (Instance *)o;
            // 实例级 __delattr__（CPython slot_tp_setattro 删侧）：按 hook_epoch 缓存 O(1) 判定
            if (pyl_type_has_custom_delattr(vm, in->type)) {
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__delattr__"), &owner);
                if (owner && owner != vm.object_type) {
                    Value bound_hook = bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook);
                    Value args[1] = {pname.get()};
                    pyl_call(vm, bound_hook, args, 1); // 返回值忽略；pyl_call 入口即挂根，nopin
                    return;
                }
            }
            pyl_inst_delattr_generic(vm, obj, NAME());
            return;
        }
        if (o->tt == T_FUNCTION) { // 函数属性字典（无该属性报错，CPython 同）
            Str *fn_attr = NAME();
            if (dunder_name(fn_attr, 7) &&
                (str_eq(fn_attr, pyl_str_c(vm, "__code__")) || str_eq(fn_attr, pyl_str_c(vm, "__closure__")) ||
                 str_eq(fn_attr, pyl_str_c(vm, "__globals__"))))
                pyl_error(vm, EXC_ATTRIBUTE, "cannot delete '%s' attribute of 'function' objects", NAME()->data);
            if (dunder_name(fn_attr, 9) && str_eq(fn_attr, pyl_rstr(vm, RID_CLASS)))
                pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
            // T_FUNCTION 可搬：generic 属性字典的 __eq__ 可重入 GC，两次删除之间须从根槽重取 fn
            Root<Value> pf(vm, obj);
            Function *fn = (Function *)v_ptr(pf.get());
            bool deleted = fn->attrs && dict_del_str_internal(vm, ::pyl::root_arg(vm, fn->attrs), NAME());
            fn = (Function *)v_ptr(pf.get());
            name = NAME();
            if (!deleted && fn->slots)
                deleted = dict_del_str_internal(vm, ::pyl::root_arg(vm, fn->slots), name);
            if (!deleted)
                pyl_error(vm, EXC_ATTRIBUTE, "function has no attribute '%s'", NAME()->data);
            return;
        }
        if (o->tt == T_MODULE) { // 模块 globals；缺失属性报 AttributeError（旧版静默吞——CPython 同文案）
            Module *m = (Module *)o;
            if (!m->globals || !dict_del_str_internal(vm, ::pyl::root_arg(vm, m->globals), NAME()))
                pyl_error(vm, EXC_ATTRIBUTE, "'module' object has no attribute '%s'", NAME()->data);
            return;
        }
        if (o->tt == T_PLUGIN) { // v13：delattr 钩子优先；-1 回落脚本属性字典（ALLOW_ATTRS）
            Root<Value> pobj(vm, obj);
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, delattr) && hk->delattr) {
                int rc = pyl_ext_hook_delattr(vm, po, NAME());
                if (rc == 0)
                    return;
                if (rc != -1) {
                    po = (PluginObj *)v_ptr(pobj.get());
                    hk = po->hooks;
                    const char *tn = hk && hk->type_name ? hk->type_name
                                                         : (po->type && po->type->name ? po->type->name->data : "plugin");
                    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, NAME()->data);
                }
                po = (PluginObj *)v_ptr(pobj.get());
                hk = po->hooks;
            }
            if (plugin_allows_attrs(hk)) {
                if (po->attrs && dict_del_str_internal(vm, ::pyl::root_arg(vm, po->attrs), NAME()))
                    return;
                const char *tn = hk && hk->type_name ? hk->type_name
                                                     : (po->type && po->type->name ? po->type->name->data : "plugin");
                pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, NAME()->data);
            }
        }
        if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            Type *meta = t->meta ? t->meta : vm.prim_types[PK_TYPE];
            if (meta != vm.prim_types[PK_TYPE]) {
                Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__delattr__"));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value args[2] = {obj, pname.get()};
                    pyl_call(vm, f, args, 2);
                    return;
                }
            }
            type_delattr_default(vm, obj, NAME());
            return;
        }
    }
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_ATTRIBUTE, "'mappingproxy' object has no attribute '%s'", NAME()->data);
    pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute");
}


} // namespace pyl
