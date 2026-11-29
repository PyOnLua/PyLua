// repr.cpp — repr()/str() 值字符串化（Python 风格）。

#include "../pyl.h"

namespace pyl {

static Str* repr_impl(VM& vm, Value v, int depth);

static Str* str_escape(VM& vm, Str* s) {
  char q = '\'';
  bool has_sq = false, has_dq = false;
  for (uint32_t i = 0; i < s->len; i++) {
    if (s->data[i] == '\'') has_sq = true;
    if (s->data[i] == '"') has_dq = true;
  }
  if (has_sq && !has_dq) q = '"';
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  sb.putc1(vm, q);
  for (uint32_t i = 0; i < s->len; i++) {
    unsigned char c = (unsigned char)s->data[i];
    switch (c) {
      case '\n': sb.put(vm, "\\n", 2); break;
      case '\t': sb.put(vm, "\\t", 2); break;
      case '\r': sb.put(vm, "\\r", 2); break;
      case '\\': sb.put(vm, "\\\\", 2); break;
      default:
        if (c == (unsigned char)q) { sb.putc1(vm, '\\'); sb.putc1(vm, (char)c); }
        else if (c < 0x20 || c == 0x7F) sb.printfmt(vm, "\\x%02x", c);
        else sb.putc1(vm, (char)c);
    }
  }
  sb.putc1(vm, q);
  return sb.finish(vm, false);
}

// bytes repr：b'..'（可打印 ASCII 直书；非打印/非 ASCII → \xHH；CPython 风格）
static Str* bytes_escape(VM& vm, const uint8_t* p, uint32_t n) {
  char q = '\'';
  bool has_sq = false, has_dq = false;
  for (uint32_t i = 0; i < n; i++) {
    if (p[i] == '\'') has_sq = true;
    if (p[i] == '"') has_dq = true;
  }
  if (has_sq && !has_dq) q = '"';
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
  sb.put(vm, "b", 1);
  sb.putc1(vm, q);
  for (uint32_t i = 0; i < n; i++) {
    uint8_t c = p[i];
    switch (c) {
      case '\n': sb.put(vm, "\\n", 2); break;
      case '\t': sb.put(vm, "\\t", 2); break;
      case '\r': sb.put(vm, "\\r", 2); break;
      case '\\': sb.put(vm, "\\\\", 2); break;
      default:
        if (c == (uint8_t)q) { sb.putc1(vm, '\\'); sb.putc1(vm, (char)c); }
        else if (c < 0x20 || c >= 0x7F) sb.printfmt(vm, "\\x%02x", c);
        else sb.putc1(vm, (char)c);
    }
  }
  sb.putc1(vm, q);
  return sb.finish(vm, false);
}

static Str* repr_impl(VM& vm, Value v, int depth) {
  if (depth > 20) return pyl_str_new(vm, "...", 3, false);
  if (v == VAL_NONE) return pyl_str_new(vm, "None", 4, true);
  if (v == VAL_TRUE) return pyl_str_new(vm, "True", 4, true);
  if (v == VAL_FALSE) return pyl_str_new(vm, "False", 5, true);
  if (v == VAL_UNDEF) return pyl_str_new(vm, "<undef>", 7, false);
  if (v_is_int(v)) return int_to_str(vm, v_int(v));
  if (v_is_double(v)) return dbl_repr(vm, v_dbl(v));
  if (!v_is_ptr(v)) return pyl_str_new(vm, "?", 1, false);
  GCObject* o = v_ptr(v);
  switch (o->tt) {
    case T_INT64: return int_to_str(vm, ((Int64*)o)->v);
    case T_BIGINT: return bi_to_str(vm, (BigInt*)o);
    case T_DECIMAL: return dec_to_repr(vm, (Decimal*)o);  // v0.15：Decimal('...') 形态
    case T_STR: return str_escape(vm, (Str*)o);
    case T_U32STR: {  // 2026-11-24 u32str 轮：与同文本 str 同 repr（文本等价模型的自然形态）
      Str* s = pyl_u32str_to_str(vm, (U32Str*)o);
      return str_escape(vm, s);
    }
    case T_BYTES:
      return bytes_escape(vm, (const uint8_t*)((Bytes*)o)->data, ((Bytes*)o)->len);
    case T_BYTEARRAY: {  // bytearray(b'..') 包裹形态（CPython 一致）
      Str* inner = bytes_escape(vm, ((ByteArray*)o)->data, ((ByteArray*)o)->size);
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.put(vm, "bytearray(", 10);
      sb.put(vm, inner->data, inner->len);
      sb.putc1(vm, ')');
      return sb.finish(vm, false);
    }
    case T_LIST: {
      List* l = (List*)o;
      PinGuard pself(vm, v);  // 嵌套列表：元素 __repr__ 可能清空外层容器并触发 GC
      PinGuard pe(vm, VAL_NONE);
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '[');
      for (uint32_t i = 0; i < l->size; i++) {
        KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：一个元素一轮，元素 repr 串拼完即放
        if (i) sb.put(vm, ", ", 2);
        Value elem = l->items[i];
        pe.rebind(elem);
        Str* s = repr_impl(vm, elem, depth + 1);
        sb.put(vm, s->data, s->len);
      }
      sb.putc1(vm, ']');
      return sb.finish(vm, false);
    }
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      PinGuard pself(vm, v);  // 嵌套元组：元素 __repr__ 可能清空外层容器并触发 GC
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '(');
      for (uint32_t i = 0; i < t->len; i++) {
        KeepRelease kr(vm);  // 保活表释放点：一个元素一轮
        if (i) sb.put(vm, ", ", 2);
        Str* s = repr_impl(vm, t->items[i], depth + 1);
        sb.put(vm, s->data, s->len);
      }
      if (t->len == 1) sb.putc1(vm, ',');
      sb.putc1(vm, ')');
      return sb.finish(vm, false);
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      PinGuard pself(vm, v);  // 嵌套字典：元素 __repr__ 可能清空外层容器并触发 GC
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '{');
      bool first = true;
      for (uint32_t i = 0; i < d->esize; i++) {
        KeepRelease kr(vm);  // 保活表释放点：一个条目一轮（k、v 另有 PinGuard，不受释放影响）
        if (!d->entries || d->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        // 键、值在进入本轮时按位拷出并钉住（2026-11-25，审核报告"致命 10"）：键的 repr 会跑
        // 用户 __repr__，其间字典可能被改写、重排——原先之后还按旧下标取 entries[i].v，打印出
        // 别的条目的值或已回收的对象
        Value kv = d->entries[i].k, vv = d->entries[i].v;
        PinGuard rk(vm, kv), rv(vm, vv);
        Str* k = repr_impl(vm, kv, depth + 1);
        PinGuard rks(vm, v_ptrv(k));  // k 跨下方第二个 repr_impl 递归（可跑用户 __repr__）保活
        sb.put(vm, k->data, k->len);
        sb.put(vm, ": ", 2);
        Str* val = repr_impl(vm, vv, depth + 1);
        sb.put(vm, val->data, val->len);
      }
      // 不因迭代期间字典被改而报错：CPython 的 dict_repr 在这种情况下照常完成（对拍）
      sb.putc1(vm, '}');
      return sb.finish(vm, false);
    }
    case T_MEMVIEW: {  // <memory at 0x...> / <released memory at 0x...>（CPython 同形；str 同 repr）。
                       // %p 本工具链无 0x 前缀——显式 0x%llx（历史坑记档）
      MemView* mv = (MemView*)o;
      return mv->released
                 ? pyl_str_fmt(vm, "<released memory at 0x%llx>", (unsigned long long)(uintptr_t)o)
                 : pyl_str_fmt(vm, "<memory at 0x%llx>", (unsigned long long)(uintptr_t)o);
    }
    case T_MAPPINGPROXY: {  // mappingproxy({...})——外层前缀 + 底层字典的 dict repr（CPython 同形）
      MappingProxy* mp = (MappingProxy*)o;
      Value dv = v_ptrv(mp->d);
      PinGuard pself(vm, v);  // 保活视图及底层 d：下面 repr_impl(字典) 会重入（元素的 __repr__）
      PinGuard pd(vm, dv);
      Str* inner = repr_impl(vm, dv, depth);  // 字典 repr 自带 "{'k': v, ...}"，深度沿用（替换外层）
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3：多路径出口自动摘登记
      sb.put(vm, "mappingproxy(", 13);
      sb.put(vm, inner->data, inner->len);
      sb.put(vm, ")", 1);
      return sb.finish(vm, false);
    }
    case T_DICTVIEW: {  // dict_keys([...]) / dict_values([...]) / dict_items([...])（CPython 同形）
      DictView* dv = (DictView*)o;
      Dict* d = dv->d;
      PinGuard pself(vm, v);  // 保活视图及底层 d，防元素 __repr__ 清外层容器并 GC
      PinGuard pe(vm, VAL_NONE);
      const char* head = dv->kind == 0 ? "dict_keys([" : dv->kind == 1 ? "dict_values([" : "dict_items([";
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.put(vm, head, (uint32_t)strlen(head));
      bool first = true;
      for (uint32_t i = 0; i < d->esize; i++) {
        KeepRelease kr(vm);  // 保活表释放点：一个条目一轮
        if (!d->entries || d->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        Str* es = nullptr;  // R12：规范 §8 创建即 nullptr
        if (dv->kind == 0) {
          Value elem = d->entries[i].k;
          pe.rebind(elem);
          es = repr_impl(vm, elem, depth + 1);
        } else if (dv->kind == 1) {
          Value elem = d->entries[i].v;
          pe.rebind(elem);
          es = repr_impl(vm, elem, depth + 1);
        } else {
          Value kv[2] = {d->entries[i].k, d->entries[i].v};
          Value tup = v_ptrv(pyl_new_tuple(vm, kv, 2));
          pe.rebind(tup);
          es = repr_impl(vm, tup, depth + 1);
        }
        sb.put(vm, es->data, es->len);
      }
      sb.put(vm, "])", 2);
      return sb.finish(vm, false);
    }
    case T_RANGE: {
      Range* r = (Range*)o;
      if (r->start == 0 && r->step == 1) return pyl_str_fmt(vm, "range(%lld)", (long long)r->stop);
      if (r->step == 1) return pyl_str_fmt(vm, "range(%lld, %lld)", (long long)r->start, (long long)r->stop);
      return pyl_str_fmt(vm, "range(%lld, %lld, %lld)", (long long)r->start, (long long)r->stop, (long long)r->step);
    }
    case T_SLICE: {
      Slice* s = (Slice*)o;
      return pyl_str_fmt(vm, "slice(%lld, %lld, %lld)", (long long)s->lo, (long long)s->hi, (long long)s->st);
    }
    case T_ARRAY:
      return arr_repr(vm, (Array*)o);  // array('i', [1, 2, 3])——2026-11-28 批次3b
    case T_FUNCTION: {
      Function* f = (Function*)o;
      return pyl_str_fmt(vm, "<function %s at %p>", f->p->name ? f->p->name->data : "<lambda>", (void*)o);
    }
    case T_NATIVE: return pyl_str_fmt(vm, "<built-in function %s>", ((Native*)o)->name ? ((Native*)o)->name->data : "?");
    case T_BOUND: {
      Bound* b = (Bound*)o;
      const char* inner = "<fn>";
      if (v_is_ptr(b->func)) {
        if (v_ptr(b->func)->tt == T_NATIVE) inner = ((Native*)v_ptr(b->func))->name ? ((Native*)v_ptr(b->func))->name->data : "?";
        else if (v_ptr(b->func)->tt == T_FUNCTION) inner = ((Function*)v_ptr(b->func))->p->name ? ((Function*)v_ptr(b->func))->p->name->data : "<lambda>";
      }
      return pyl_str_fmt(vm, "<bound method %s>", inner);
    }
    case T_TYPE: {
      // 元类覆盖了 __repr__：以它为准（CPython：repr(C) 调 type(C).__repr__(C)）。与上 T_INSTANCE
      // 的差别：那里返回值要跨递归 pyl_strvalue 的重入所以钉住，这里直接用返回的 str、不重入。
      // 元类是 type 时其 MRO 上的 __repr__ 是原生实现，不算覆盖（一次指针比较 + 一次字典查找）
      Type* t = (Type*)o;
      Type* meta = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (meta != vm.prim_types[PK_TYPE]) {
        Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__repr__"));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value r = pyl_call(vm, f, &v, 1);
          // 返回值须是 str（CPython：__repr__() must return a str, not int）——不走 pyl_strvalue
          // 的 __str__ 回落（那样 42 会被印成 '42'）。这里不重入（错误分支只查字典、报错），
          // 所以不需要像上面 T_INSTANCE 那样钉住返回值
          if (!(v_is_ptr(r) && v_ptr(r)->tt == T_STR)) {
            Str* mn = meta->name ? meta->name : nullptr;
            Str* mname = mn ? mn : pyl_str_c(vm, "?");
            Str* qn = mname;
            Value qv;
            if (meta->dict && dict_get_str(vm, meta->dict, pyl_str_c(vm, "__qualname__"), &qv) &&
                v_is_ptr(qv) && v_ptr(qv)->tt == T_STR)
              qn = (Str*)v_ptr(qv);
            else if (meta->qualname) qn = meta->qualname;
            pyl_error(vm, EXC_TYPE, "%s.__repr__() must return a str, not %s",
                      qn->data, pyl_type_name(vm, r));
          }
          return (Str*)v_ptr(r);
        }
      }
      // CPython 同型：静态（内建）类型只印类名 <class 'int'>；脚本类 <class '模块.限定名'>——模块取
      // 类字典当前的 __module__、限定名取槽位（类字典里有同名条目则以其为准），模块为 builtins
      // 或缺失时不带前缀。两项都动态读取：建类后改 __module__/__qualname__ 会改变 repr。
      // 静态类型的类字典里带所属模块的（re.Pattern、_csv.reader 等）同样带前缀
      const char* nm = t->name ? t->name->data : "?";
      Value mv, qv;
      const char* mod = nullptr;
      const char* qual = t->qualname ? t->qualname->data : nm;
      if (t->dict) {
        if (dict_get_str(vm, t->dict, pyl_str_c(vm, "__module__"), &mv) && v_is_ptr(mv) &&
            v_ptr(mv)->tt == T_STR && ((Str*)v_ptr(mv))->len)
          mod = ((Str*)v_ptr(mv))->data;
        if (t->prim_kind == 0xFF && t != vm.object_type &&
            dict_get_str(vm, t->dict, pyl_str_c(vm, "__qualname__"), &qv) && v_is_ptr(qv) &&
            v_ptr(qv)->tt == T_STR)
          qual = ((Str*)v_ptr(qv))->data;
      }
      if (t->prim_kind != 0xFF || t == vm.object_type) qual = nm;
      if (!mod || strcmp(mod, "builtins") == 0) return pyl_str_fmt(vm, "<class '%s'>", qual);
      return pyl_str_fmt(vm, "<class '%s.%s'>", mod, qual);
    }
    case T_MODULE: return pyl_str_fmt(vm, "<module '%s'>", ((Module*)o)->name ? ((Module*)o)->name->data : "?");
    case T_COROUTINE: return pyl_str_new(vm, "<generator object>", 19, false);
    case T_ITER: return pyl_str_new(vm, "<iterator>", 10, false);
    case T_NATITER: {  // 惰性原生迭代器（2026-11-28）：CPython 同名形态（不带地址——
        // 本仓迭代器 repr 惯例同 <iterator>，地址不可断言）
      switch (((NatIter*)o)->kind) {
        case 1: return pyl_str_new(vm, "<map object>", 13, false);
        case 2: return pyl_str_new(vm, "<filter object>", 15, false);
        case 3: return pyl_str_new(vm, "<zip object>", 12, false);
        case 5: return pyl_str_new(vm, "<enumerate object>", 18, false);  // 批次5E-#7
        case 6: return pyl_str_new(vm, "<reversed object>", 17, false);   // 批次5E-#7
        default: return pyl_str_new(vm, "<callable_iterator object>", 27, false);
      }
    }
    case T_SUPER: return pyl_str_new(vm, "<super>", 7, false);
    case T_WRAPPER: return pyl_str_new(vm, "<property>", 10, false);
    case T_FILE: {
      File* f = (File*)o;
      if (f->closed) return pyl_str_new(vm, "<closed file>", 13, false);
      return pyl_str_fmt(vm, "<file %s%s>", f->writable ? "w" : "r", f->writable ? "" : "");
    }
    case T_REGEX: {
      Regex* re = (Regex*)o;
      // pattern 为 Value（str|bytes，v0.11）——repr 恒 str 形态（bytes 取其字节）
      if (v_is_ptr(re->pattern) && v_ptr(re->pattern)->tt == T_STR)
        return pyl_str_fmt(vm, "re.compile('%s')", ((Str*)v_ptr(re->pattern))->data);
      return pyl_str_fmt(vm, "re.compile(b'%.*s')",
                         v_bl_len(re->pattern), (const char*)v_bl_data(re->pattern));
    }
    case T_CHANNEL:  // threads（v0.10）：句柄式
      return pyl_str_fmt(vm, "<Channel id=%d>", ((Channel*)o)->cid);
    case T_THREAD:
      return pyl_str_fmt(vm, "<Thread id=%d>", ((ThreadH*)o)->tid);
    case T_CSVDIALECT:  // _csv（2026-11-24 csv 轮）
      return pyl_str_new(vm, "<_csv.Dialect object>", 20, false);
    case T_CSVREADER:
      return pyl_str_fmt(vm, "<_csv.reader object at %p>", (void*)o);
    case T_CSVWRITER:
      return pyl_str_fmt(vm, "<_csv.writer object at %p>", (void*)o);
    case T_PLUGIN: {  // loadlib（v0.12）：句柄式——显示插件钩子表登记的类型名
      PluginObj* po = (PluginObj*)o;
      const char* tn = po->hooks && po->hooks->type_name ? po->hooks->type_name : "plugin";
      return pyl_str_fmt(vm, "<plugin object %s>", tn);
    }
    case T_REMATCH: {
      ReMatch* m = (ReMatch*)o;
      bool is_bl = v_is_byteslike(m->subject);
      const char* p = is_bl ? (const char*)v_bl_data(m->subject)
                            : ((Str*)v_ptr(m->subject))->data;
      uint32_t slen = is_bl ? v_bl_len(m->subject) : ((Str*)v_ptr(m->subject))->len;
      int32_t s0 = m->spans[0], s1 = m->spans[1];
      if (!p || s0 < 0 || s1 < s0 || (uint32_t)s1 > slen) {
        if (s0 < 0) s0 = 0;
        if ((uint32_t)s0 > slen) s0 = (int32_t)slen;
        if (s1 < s0) s1 = s0;
        if ((uint32_t)s1 > slen) s1 = (int32_t)slen;
      }
      return pyl_str_fmt(vm, "<re.Match object; span=(%d, %d), match='%.*s'>",
                         m->spans[0], m->spans[1],
                         p ? (int)(s1 - s0) : 0, p ? p + s0 : "");
    }
    case T_SET: {
      Set* s = (Set*)o;
      bool frozen = s->frozen != 0;
      if (s->items->elive == 0)
        return pyl_str_new(vm, frozen ? "frozenset()" : "set()", frozen ? 11 : 5, false);
      PinGuard pself(vm, v);  // 嵌套集合：元素 __repr__ 可能清空外层容器并触发 GC
      PinGuard pe(vm, VAL_NONE);
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      if (frozen) sb.put(vm, "frozenset(", 10);
      sb.putc1(vm, '{');
      bool first = true;
      for (uint32_t i = 0; i < s->items->esize; i++) {
        KeepRelease kr(vm);  // 保活表释放点：一个元素一轮
        if (!s->items->entries || s->items->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        Value elem = s->items->entries[i].k;
        pe.rebind(elem);
        Str* es = repr_impl(vm, elem, depth + 1);
        sb.put(vm, es->data, es->len);
      }
      sb.putc1(vm, '}');
      if (frozen) sb.putc1(vm, ')');
      return sb.finish(vm, false);
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__repr__"));
      if (f != VAL_UNDEF) {
        // 传不钉（2026-11-25）：v 只作为实参传出，调用后不再解引用——无需 pin。
        // 返回值 r 要跨递归 pyl_strvalue 的重入继续使用——这才是真正需要根的那一种
        Value r = pyl_call(vm, f, &v, 1);
        PinGuard rp(vm, r);  // r 仅存 C 局部——跨递归 pyl_strvalue 的 __str__ 重入保活
        return pyl_strvalue(vm, r);  //（__repr__ 返回实例形态）
      }
      return pyl_str_fmt(vm, "<%s object at %p>", pyl_type_name(vm, v), (void*)o);
    }
    default: return pyl_str_new(vm, "<object>", 8, false);
  }
}

Str* pyl_repr(VM& vm, Value v) { return repr_impl(vm, v, 0); }

Str* pyl_strvalue(VM& vm, Value v) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) return (Str*)v_ptr(v);
  if (v_is_ptr(v) && v_ptr(v)->tt == T_U32STR) {
    // 2026-11-24 u32str 轮：str(u)——print/f-string/%s/format 的文本咽喉点（置于 T_STR
    // 快路径之后）。纯转码、不跑用户代码——操作数无需 pin（2026-11-25）
    return pyl_u32str_to_str(vm, (U32Str*)v_ptr(v));
  }
  if (v_is_ptr(v) && v_ptr(v)->tt == T_DECIMAL)  // v0.15：sci 形态（≠repr——Decimal('...')）
    return dec_to_str(vm, (Decimal*)v_ptr(v));
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__str__"));
    if (f == VAL_UNDEF) f = type_find_attr(vm, in->type, pyl_str_c(vm, "__repr__"));
    if (f != VAL_UNDEF) {
      // 传不钉（2026-11-25）：v 只作为实参传出，调用后不再解引用——无需 pin
      //（str 快路径与本分支前均零开销）。返回值 r 跨递归重入继续使用——需要根
      Value r = pyl_call(vm, f, &v, 1);
      PinGuard rp(vm, r);  // r 仅存 C 局部——跨递归 pyl_strvalue 的 __str__ 重入保活
      if (v_is_ptr(r) && v_ptr(r)->tt == T_STR) return (Str*)v_ptr(r);
      return pyl_strvalue(vm, r);
    }
  }
  return repr_impl(vm, v, 0);
}

}  // namespace pyl

