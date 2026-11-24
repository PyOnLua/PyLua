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
      PinGuard sp(vm, v_ptrv(s));  // 转码产物 fresh 无根——跨 str_escape 的 put 扩容窗
      return str_escape(vm, s);
    }
    case T_BYTES:
      return bytes_escape(vm, (const uint8_t*)((Bytes*)o)->data, ((Bytes*)o)->len);
    case T_BYTEARRAY: {  // bytearray(b'..') 包裹形态（CPython 一致）
      Str* inner = bytes_escape(vm, ((ByteArray*)o)->data, ((ByteArray*)o)->size);
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      PinGuard rip(vm, v_ptrv(inner));  // C 级：产物跨 put 扩容窗（增长后 memcpy 仍读源）
      sb.put(vm, "bytearray(", 10);
      sb.put(vm, inner->data, inner->len);
      sb.putc1(vm, ')');
      return sb.finish(vm, false);
    }
    case T_LIST: {
      List* l = (List*)o;
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '[');
      for (uint32_t i = 0; i < l->size; i++) {
        if (i) sb.put(vm, ", ", 2);
        Str* s = repr_impl(vm, l->items[i], depth + 1);
        PinGuard rp(vm, v_ptrv(s));  // C 级：产物跨 put 扩容窗
        sb.put(vm, s->data, s->len);
      }
      sb.putc1(vm, ']');
      return sb.finish(vm, false);
    }
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '(');
      for (uint32_t i = 0; i < t->len; i++) {
        if (i) sb.put(vm, ", ", 2);
        Str* s = repr_impl(vm, t->items[i], depth + 1);
        PinGuard rp(vm, v_ptrv(s));  // C 级：产物跨 put 扩容窗
        sb.put(vm, s->data, s->len);
      }
      if (t->len == 1) sb.putc1(vm, ',');
      sb.putc1(vm, ')');
      return sb.finish(vm, false);
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.putc1(vm, '{');
      bool first = true;
      for (uint32_t i = 0; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        Str* k = repr_impl(vm, d->entries[i].k, depth + 1);
        PinGuard rk(vm, v_ptrv(k));  // C 级：产物跨 put 扩容窗
        sb.put(vm, k->data, k->len);
        sb.put(vm, ": ", 2);
        Str* val = repr_impl(vm, d->entries[i].v, depth + 1);
        PinGuard rv(vm, v_ptrv(val));  // C 级：产物跨 put 扩容窗
        sb.put(vm, val->data, val->len);
      }
      sb.putc1(vm, '}');
      return sb.finish(vm, false);
    }
    case T_DICTVIEW: {  // dict_keys([...]) / dict_values([...]) / dict_items([...])（CPython 同形）
      DictView* v = (DictView*)o;
      Dict* d = v->d;
      const char* head = v->kind == 0 ? "dict_keys([" : v->kind == 1 ? "dict_values([" : "dict_items([";
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      sb.put(vm, head, (uint32_t)strlen(head));
      bool first = true;
      for (uint32_t i = 0; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        Str* es = nullptr;  // R12：规范 §8 创建即 nullptr
        if (v->kind == 0) {
          es = repr_impl(vm, d->entries[i].k, depth + 1);
        } else if (v->kind == 1) {
          es = repr_impl(vm, d->entries[i].v, depth + 1);
        } else {
          Value kv[2] = {d->entries[i].k, d->entries[i].v};
          es = repr_impl(vm, v_ptrv(pyl_new_tuple(vm, kv, 2)), depth + 1);
        }
        PinGuard res(vm, v_ptrv(es));  // C 级：产物跨 put 扩容窗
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
    case T_TYPE: return pyl_str_fmt(vm, "<class '%s'>", ((Type*)o)->name ? ((Type*)o)->name->data : "?");
    case T_MODULE: return pyl_str_fmt(vm, "<module '%s'>", ((Module*)o)->name ? ((Module*)o)->name->data : "?");
    case T_COROUTINE: return pyl_str_new(vm, "<generator object>", 19, false);
    case T_ITER: return pyl_str_new(vm, "<iterator>", 10, false);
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
      const char* p = v_is_byteslike(m->subject) ? (const char*)v_bl_data(m->subject)
                                                 : ((Str*)v_ptr(m->subject))->data;
      return pyl_str_fmt(vm, "<re.Match object; span=(%d, %d), match='%.*s'>",
                         m->spans[0], m->spans[1],
                         (int)(m->spans[1] - m->spans[0]), p + m->spans[0]);
    }
    case T_SET: {
      Set* s = (Set*)o;
      bool frozen = s->frozen != 0;
      if (s->items->elive == 0)
        return pyl_str_new(vm, frozen ? "frozenset()" : "set()", frozen ? 11 : 5, false);
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);  // L3（2026-11-23）：多路径出口自动摘登记
      if (frozen) sb.put(vm, "frozenset(", 10);
      sb.putc1(vm, '{');
      bool first = true;
      for (uint32_t i = 0; i < s->items->esize; i++) {
        if (s->items->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.put(vm, ", ", 2);
        first = false;
        Str* es = repr_impl(vm, s->items->entries[i].k, depth + 1);
        PinGuard res(vm, v_ptrv(es));  // C 级：产物跨 put 扩容窗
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
        // 咽喉点内置 pin（L2，2026-11-23 pin 审计）：__repr__ 重入期操作数挂根——
        // pyl_call 入口 stack_grow 的 emergency 窗在实参入栈复制之前（pyl_hash/eq/
        // cmp/truthy/len/contains 同族，宿主 fresh 值直调面）
        uint32_t pv = gc_pin(vm, v);
        Value r = pyl_call(vm, f, &v, 1);
        gc_unpin(vm, pv);
        PinGuard rp(vm, r);  // L3：r 仅存 C 局部——strvalue 的 __str__ 重入可触发 GC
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
    // 快路径之后）。咽喉点内置 pin（同下方实例分支）：to_str 分配期间读操作数——宿主
    // fresh 值直调面无根
    PinGuard op(vm, v);
    return pyl_u32str_to_str(vm, (U32Str*)v_ptr(v));
  }
  if (v_is_ptr(v) && v_ptr(v)->tt == T_DECIMAL)  // v0.15：sci 形态（≠repr——Decimal('...')）
    return dec_to_str(vm, (Decimal*)v_ptr(v));
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__str__"));
    if (f == VAL_UNDEF) f = type_find_attr(vm, in->type, pyl_str_c(vm, "__repr__"));
    if (f != VAL_UNDEF) {
      // 咽喉点内置 pin（L2，2026-11-23 pin 审计）：__str__/__repr__ 重入期操作数挂根
      // （入口 stack_grow emergency 窗；str 快路径与本分支前均零开销）
      uint32_t pv = gc_pin(vm, v);
      Value r = pyl_call(vm, f, &v, 1);
      gc_unpin(vm, pv);
      PinGuard rp(vm, r);  // L3：递归 strvalue 的 __str__ 重入可 GC
      if (v_is_ptr(r) && v_ptr(r)->tt == T_STR) return (Str*)v_ptr(r);
      return pyl_strvalue(vm, r);
    }
  }
  return repr_impl(vm, v, 0);
}

}  // namespace pyl

