// gc_internal.h — gc.cpp 与 gc_forensic.cpp 的内部共享声明（不入 embed kit）。
#ifndef PYL_GC_INTERNAL_H
#define PYL_GC_INTERNAL_H

#include "../pyl.h"

namespace pyl {

// GC::arr_flags 位（gc.cpp / gc_forensic.cpp 共用）
enum : uint8_t {
  GC_F_GRAY_OVERFLOW = 1,
  GC_F_REM_OVERFLOW = 2,
  // nursery 侧表扩容失败（OOM）：对应表不再可信，收口/预扫改全扫 from-space。
  // 三张表分开记：各消费点独立判断，全扫成功后清位；仍有失败则位保持（下轮继续全扫）。
  GC_F_NRS_PAYLOAD = 4,  // nrs_payload：gc_nursery_finish 的死亡 payload 释放
  GC_F_NRS_FINALS = 8,   // nrs_finals：__del__ 实例预扫
  GC_F_NRS_VIEWS = 16,   // nrs_views：MemView owner/导出计数收口
  // 清扫窗口内（atomic 标记已结束）写屏障登记 OLD→幼年边失败：该边不再被全量标记覆盖，
  // 下一轮 minor 必须 gc_full 兜底。与 GC_F_REM_OVERFLOW（可被本轮标记覆盖）区分开。
  GC_F_REM_PENDING = 32,
};

// gc.cpp 定义：类型注册表名表（gc_register_type 填写；法证输出读取）
extern const char* g_gc_names[T_COUNT];

// gc_forensic.cpp 定义：注册表分派失败法证（traverse/free_payload 咽喉调用，abort 前打印持有者反扫/帧链/根集定位）
[[noreturn]] void gc_registry_abort_forensic(VM& vm, GCObject* o, const char* kind,
                                             uint8_t tt, const char* why);
// gc_forensic.cpp 定义：漏标反扫
void report_still_referenced(VM& vm, GCObject* victim);
// gc_forensic.cpp 定义：堆引用完整性校验（apicheck 档每 minor 尾执法）。
// pre_sweep=true（full minor 收口前）：链上仍有待 sweep 的死对象，只审活口。
void gc_debug_validate(VM& vm, bool pre_sweep = false);
#ifdef PYLUA_APICHECK
// gc_forensic.cpp 定义：分代不变式①——propagate 后活对象不得仍指 from-space（漏登记边）
void gc_apicheck_no_fromspace_refs(VM& vm, const char* where);
#endif
#ifdef PYL_VM_TRACE
// gc_forensic.cpp 定义：mark_obj_gray 的尸体反扫 [实验 C]（trace 档专用）
void gc_trace_mark_dead(VM& vm, GCObject* o);
#endif

}  // namespace pyl

#endif  // PYL_GC_INTERNAL_H
