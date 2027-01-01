# PyOnLua `src/` 函数重入分类清单

> 生成日期 2027-01-01，基于当前工作树（分支 `fiber`，HEAD `c37b95ea`）。所有结论由**代码级精确调用图闭包**得出，
> 不采信 `tools/reentry_map.py` 的分类和源码注释的结论；决定分类的关键路径均逐条读码核实（§6）。
> 范围：`src/` 下除 `src/ext/` 外的全部内核源码，按 Linux 构建配置（`build.sh release` 的内核参数：
> `-std=c++20 -fexceptions -DPYLUA_CPP_THROW=1 -fno-rtti`）分析；Windows-only 代码未参与编译，按读码单列于 §5。

## 0. 修订记录（2027-01-01）

**VM 内部字典访问改用 `dict_*_str_internal`，重算分类：**

此前 `dict_get_str` / `dict_set_str` / `dict_del_str` / `dict_find_index_str` 在字典转为 generic 后回退通用路径，
对探测环上的实例键调用 `__eq__`/`__hash__`；凡对用户可见字典（属性字典、模块全局、类字典、方法表、kwargs、注册表）
做字符串键读写的 VM 内部函数都因此被判为条件重入（C）。本次改动：

- `src/core/obj_dict.cpp` 新增 `dict_del_str_internal`、`dict_find_index_str_internal`（`dict_get_str_internal` / `dict_set_str_internal` 已有），
  四个 `_internal` 函数只走 `dict_probe_str`（只比对 T_STR 键，**不重入**）；触发的 rehash 只用备注哈希与 `hash_plain`。
- 把 55 个文件里 547 处 VM 内部字典调用点改为 `_internal` 变体（属性/全局/类/方法表/kwargs/注册表/异常属性/线程共享元数据等）；
- 随后把剩余调用点也全部改为 `_internal`：`src/vm/vm_exec.cpp` 4 处用户 `d[key]` 快路径（`!d->generic` 守卫下）、`src/core/obj_dict.cpp` 通用入口的 4 处 str 键转发、
  `src/runtime/methods_str.cpp` 的 `%` 格式化映射、`src/runtime/loadlib_api_v13.cpp` 插件 API `x_dict_get_cstr`。
- 公开的 `dict_get_str` / `dict_set_str` / `dict_del_str` / `dict_find_index_str` **仅保留兼容**（函数体仍保留 generic 回退语义，但已无任何调用方）；
  分类器中它们仍是“闸门”（体内可到达通用路径），但不再被任何路径调用。
- 效果（IR 级，重新生成 136 个 TU 的 IR 后重跑精确调用图）：C→A **251** 个函数；总计 A 4094 → 4349，U 313 → 313，C 851 → 600。
- 语义边界：非 T_STR 键即使 `__hash__`/`__eq__` 自称等于某属性名，也不再被 VM 内部的按名查找命中
  （原 suite 用例 `616`（str 子类实例键）与 `719`（EvilKey 哈希碰撞）据此按新语义更新）。

## 1. 口径

“重入”指：函数执行期间**可能触发 GC 回收**（年轻代搬迁 / major 标记清扫，含回收期间运行的终结器、弱引用回调、
对象释放钩子），**或可能执行用户脚本 / native 函数 / `.pil` 插件 / 宿主回调代码，或发生纤程（Fiber / GreenThread）切换**。
满足任一条即算“会重入”。

| 类别 | 含义 |
|---|---|
| **A 肯定不重入** | 沿调用图到不了任何重入原语（GC 入口、脚本/native/插件/宿主执行点、JIT 代码、纤程切换、`pyl_call` 族）。分配可能抛 OOM（`MemoryError` / `std::bad_alloc`），但**不会**触发回收，也不会执行用户代码。`dict_get_str_internal` / `dict_set_str_internal` / `dict_del_str_internal` / `dict_find_index_str_internal`（及 `dict_probe_str`、`dict_get_str_view`、`dict_get_str_join_view`）属于 A。 |
| **B1 确认重入（U）** | 不依赖操作数：只要被调用，就存在触发 GC / 执行脚本、native、插件、宿主代码 / 切换纤程的路径。 |
| **B2 条件重入（C）** | 是否重入取决于操作数：仅当操作数是带 dunder 的用户实例、插件对象、用户可调用对象等时才执行用户代码。 |

清单 A 的标记：**⚠** 可抛异常（典型为 OOM）；**◆** mm 回收器内部函数；**△** 仅在 GC 回收期间执行的引擎回调
（标记 / 清除 / 搬迁修复 / 释放钩子）；**◇** 经 `vm.alloc_fn` 调用宿主分配器；**λ** 函数体内含 lambda。

## 2. 统计

合并后函数 **4798** 个（IR 定义 5262 个；lambda 体并入所属函数，模板实例化合并，同名重载仅在结论一致时合并），涉及 180 个文件：

| 类别 | 数量 |
|---|---|
| A 肯定不重入 | **3915** |
| B1 确认重入 | **297** |
| B2 条件重入 | **586**（常见触发 576，仅罕见触发 10） |

A 中：可抛异常 2420；mm 回收器内部 244；仅回收期执行的引擎回调 239；经宿主分配器 26。

## 3. 清单 A：肯定不重入的函数

按 文件 → 命名空间/类 → 函数 排列；标记含义见 §1。

**`src/compiler/ast.h`**

- `pyl::Node`：`Node`、`~Node`
- `pyl::NodeArena`：`NodeArena`、`alloc` ⚠、`~NodeArena`

**`src/compiler/cg_compr.cpp`**

- `pyl::Codegen`：`collect_targets` ⚠、`compr_has_async` ⚠ λ、`compr_loops` ⚠、`compr_node_fallback` ⚠ λ、`compr_pure_name_target`、`compr_scope_fallback` ⚠、`expr_uses_any_of`、`gen_compr` ⚠、`gen_compr_inline` ⚠

**`src/compiler/cg_driver.cpp`**

- `pyl`：`pyl_code_reg_bound`、`pyl_compile` ⚠、`pyl_dump_proto`、`pyl_inst_reg_hi` λ、`pyl_repl_is_expr` ⚠、`syn_diag`
- `pyl::Codegen`：`compile_toplevel` ⚠
- `pyl::SrcNewlineNorm`：`SrcNewlineNorm` ⚠、`~SrcNewlineNorm`

**`src/compiler/cg_expr.cpp`**

- `pyl::Codegen`：`emit_cmp` ⚠、`emit_const_value` ⚠、`emit_seq` ⚠、`exp` ⚠、`exp_to` ⚠、`fold_const` ⚠ λ、`gen_args_slow` ⚠、`gen_call` ⚠ λ、`gen_slice_sub` ⚠、`gen_slice_value` ⚠、`parse_subexpr` ⚠、`pop_to_op`、`try_fused_cmp_jmp` ⚠

**`src/compiler/cg_fstr.cpp`**

- `pyl::Codegen`：`gen_fspec<…>` ⚠ λ、`gen_fstr` ⚠ λ、`parse_fstr_part` ⚠ λ

**`src/compiler/cg_func_class.cpp`**

- `pyl::Codegen`：`gen_ann_add` ⚠、`gen_ann_stmt` ⚠、`gen_class` ⚠、`gen_def` ⚠ λ、`gen_def_annotate` ⚠、`gen_dflt_thunk` ⚠、`gen_tp_finish` ⚠、`gen_tp_scope` ⚠、`gen_tp_tuple` ⚠、`gen_type_alias` ⚠、`gen_with_tparams` ⚠

**`src/compiler/cg_peephole.cpp`**

- `pyl`：`peephole` ⚠ λ
- `pyl::(匿名命名空间)`：`compute_liveness` ⚠ λ、`inst_rw` λ、`is_k_binop`、`k_binop_for`、`mbit`、`meq`、`mset`、`mzero`、`producer_retargetable` ⚠、`replace_a`
- `pyl::(匿名命名空间)::Live`：`Live`、`is_live_out` ⚠、`~Live`
- `pyl::(匿名命名空间)::PeepCtx`：`PeepCtx`、`~PeepCtx`

**`src/compiler/cg_proto.cpp`**

- `pyl::Codegen`：`finish_proto<…>` ⚠ ◇ λ、`fn_qual_prefix` ⚠、`scan_yield` ⚠ λ、`thread_jumps` ⚠

**`src/compiler/cg_scope.cpp`**

- `pyl::Codegen`：`bind_name_into` ⚠、`capture_upval` ⚠、`collect_bound` ⚠ λ、`collect_comp_walrus<…>` ⚠ λ、`collect_dflt_bound` ⚠、`collect_pat_captures` ⚠、`resolve` ⚠

**`src/compiler/cg_stmt.cpp`**

- `pyl::Codegen`：`emit_finally_chain` ⚠、`emit_finally_last` ⚠、`emit_finally_layer` ⚠、`gen_augassign` ⚠、`gen_await_to` ⚠、`gen_match` ⚠、`gen_pattern` ⚠、`gen_try` ⚠、`gen_with` ⚠、`gen_yf_seq` ⚠、`load_int` ⚠、`loop_finally_from` ⚠、`patch_breaks` ⚠、`stmt` ⚠、`stmt_core` ⚠、`store_name` ⚠、`store_target` ⚠ λ、`try_group_close` ⚠、`try_group_close_active` ⚠、`try_group_new` ⚠、`try_group_open` ⚠、`try_group_reopen` ⚠、`try_group_set_end` ⚠、`try_group_set_handler` ⚠、`try_group_set_hend` ⚠、`with_item` ⚠

**`src/compiler/codegen_internal.h`**

- `pyl::CGError`：`CGError`、`operator=`、`~CGError`
- `pyl::Codegen`：`Codegen`、`for_each_fstr_sub<…>` ⚠ λ、`~Codegen`
- `pyl::FinallyCtx`：`FinallyCtx`
- `pyl::FnState`：`FnState`、`check_span` ⚠、`emit` ⚠、`find_local` ⚠、`here`、`intern_c` ⚠、`kconst` ⚠、`kint` ⚠、`kname_op` ⚠、`kstr` ⚠、`raw_emit` ⚠、`reg` ⚠、`reserve_span` ⚠、`set_sbx` ⚠、`~FnState`
- `pyl::GenGuard`：`GenGuard` ⚠、`~GenGuard`
- `pyl::LocalVar`：`LocalVar`
- `pyl::LoopCtx`：`LoopCtx` ⚠、`~LoopCtx`
- `pyl::RegWater`：`RegWater`、`operator int`、`operator++`、`operator=`

**`src/compiler/lexer.cpp`**

- `pyl`：`hexval`、`is_name_char`、`is_name_start`、`kw_lookup`
- `pyl::Lexer`：`Lexer` ⚠、`getc_`、`handle_indentation` ⚠、`lex_fstring_inner` ⚠、`lex_name` ⚠、`lex_number` ⚠、`lex_op` ⚠ λ、`lex_string` ⚠、`peekc`、`read_escape` ⚠、`run` ⚠、`tok_col` ⚠

**`src/compiler/lexer.h`**

- `pyl::FStrPart`：`FStrPart` ⚠、`operator=` ⚠、`~FStrPart`
- `pyl::LexError`：`LexError`、`operator=`、`~LexError`
- `pyl::Lexer`：`~Lexer`
- `pyl::Token`：`Token` ⚠、`~Token`

**`src/compiler/parser.h`**

- `pyl::NestGuard`：`~NestGuard`
- `pyl::ParseError`：`ParseError`、`operator=`、`~ParseError`
- `pyl::Parser`：`Parser` ⚠、`advance` ⚠、`at` ⚠、`at_kw` ⚠、`at_op` ⚠、`cur` ⚠、`parse_arith` ⚠、`parse_bitand` ⚠、`parse_bitor` ⚠、`parse_bitxor` ⚠、`parse_expr` ⚠、`parse_shift` ⚠、`parse_term` ⚠、`peek` ⚠、`~Parser`

**`src/compiler/parser_expr.cpp`**

- `pyl::Parser`：`at_walrus` ⚠、`binchain1` ⚠、`binchain2` ⚠、`binchain4` ⚠、`parse_and` ⚠、`parse_atom` ⚠ λ、`parse_await_primary` ⚠、`parse_comparison` ⚠、`parse_compr` ⚠、`parse_dict_or_comp` ⚠ λ、`parse_display_elem` ⚠、`parse_exprlist` ⚠、`parse_factor` ⚠、`parse_lambda` ⚠、`parse_list_or_comp` ⚠、`parse_not` ⚠、`parse_or` ⚠、`parse_pipe` ⚠、`parse_postfix_expr` ⚠、`parse_power` ⚠、`parse_qq` ⚠、`parse_slice` ⚠、`parse_slice_item` ⚠、`parse_star_or_postfix` ⚠、`parse_star_or_postfix_expr` ⚠、`parse_subscript_list` ⚠、`parse_target_bracket` ⚠、`parse_target_list` ⚠、`parse_target_paren` ⚠、`parse_ternary` ⚠、`parse_walrus` ⚠、`parse_yield_expr` ⚠、`target_has_star`

**`src/compiler/parser_pattern.cpp`**

- `pyl::Parser`：`at_name_kw` ⚠、`match_stmt_ahead` ⚠、`parse_map_key` ⚠、`parse_match` ⚠、`parse_pat_or` ⚠、`parse_pattern` ⚠、`parse_pattern_atom` ⚠、`parse_pattern_map` ⚠、`parse_pattern_nested` ⚠、`parse_pattern_seq` ⚠、`parse_pattern_seq_tail` ⚠、`parse_pattern_star_elem` ⚠、`parse_pattern_term` ⚠、`pat_caps_has` ⚠、`pat_caps_merge` ⚠、`pat_caps_same` ⚠、`pat_capture` ⚠、`wrap_as_pattern` ⚠

**`src/compiler/parser_stmt.cpp`**

- `pyl::Parser`：`ann_node` ⚠、`capture_docstring` ⚠、`desugar_docstring` ⚠、`expect_newline` ⚠、`expect_op` ⚠、`mk_annotate_none` ⚠、`nd` ⚠、`nest_enter` ⚠、`params_ok` ⚠、`parse_annassign` ⚠、`parse_block` ⚠、`parse_block_tail` ⚠、`parse_class` ⚠、`parse_def` ⚠ λ、`parse_for` ⚠、`parse_if` ⚠、`parse_import` ⚠、`parse_import_from` ⚠ λ、`parse_module` ⚠、`parse_simple_statement` ⚠、`parse_statement` ⚠、`parse_try` ⚠、`parse_type_alias` ⚠、`parse_type_params` ⚠、`parse_while` ⚠、`parse_with` ⚠、`prev_end_pos` ⚠、`stmt_is_assignment` ⚠

**`src/compiler/serial.cpp`**

- `pyl`：`alloc_proto` ⚠ ◇ λ、`crc32_buf`、`deser_proto` ⚠ λ、`m6_crypt`、`m6_derive`、`m6_make_salt` ⚠、`pyl_deserialize_buf` ⚠、`pyl_plc_version`、`pyl_serialize` ⚠、`rd_u32le`、`rd_u64le`、`rstr_opt` ⚠、`rstr_opt_view`、`ser_host_le` λ、`ser_proto` ⚠、`xtea_crypt_block`
- `pyl::DeserBufGuard`：`~DeserBufGuard` ⚠
- `pyl::Reader`：`charge`、`r32`、`r64`、`r8`、`rem`、`rstr`
- `pyl::StrView`：`StrView`
- `pyl::Writer`：`Writer`、`w32` ⚠、`w64` ⚠、`w8` ⚠、`wbytes` ⚠、`wstr` ⚠、`wstr_opt` ⚠、`~Writer`

**`src/core/aio.cpp`**

- `pyl`：`aio_accept` ⚠、`aio_close_fd` ⚠ λ、`aio_connect` ⚠、`aio_get` ⚠、`aio_init`、`aio_listen` ⚠、`aio_local_port`、`aio_pending` ⚠、`aio_poll` ⚠、`aio_recv` ⚠、`aio_send` ⚠、`err_push` ⚠、`ev_push` ⚠、`pyl_aio_accept` ⚠、`pyl_aio_close` ⚠、`pyl_aio_connect` ⚠、`pyl_aio_destroy` ⚠、`pyl_aio_listen` ⚠、`pyl_aio_local_port`、`pyl_aio_mark_posts` ⚠ △、`pyl_aio_pending` ⚠、`pyl_aio_poll_events` ⚠、`pyl_aio_post` ⚠、`pyl_aio_recv` ⚠、`pyl_aio_release_owner` ⚠ λ、`pyl_aio_running`、`pyl_aio_send` ⚠、`pyl_aio_socket` ⚠、`pyl_aio_unwatch` ⚠ λ、`pyl_aio_wake` ⚠、`pyl_aio_wake_handle`、`pyl_aio_wake_ref`、`pyl_aio_wake_unref` △、`pyl_aio_warm` ⚠、`pyl_aio_watch` ⚠、`pyl_aio_watch_cb` ⚠、`set_blocking_hint_connect`、`sock_create`、`tok_alloc`、`wake_post_locked`、`watch_new` ⚠
- `pyl::AioKeptGuard`：`~AioKeptGuard` ⚠

**`src/core/aio_internal.h`**

- `pyl`：`fd_to_sock`、`sock_to_fd`
- `pyl::AioEvent`：`AioEvent`、`~AioEvent`
- `pyl::AioState`：`AioState` ⚠、`~AioState`
- `pyl::AioWake`：`AioWake` ⚠、`~AioWake` △
- `pyl::FdEntry`：`FdEntry`、`~FdEntry`
- `pyl::Watcher`：`~Watcher`

**`src/core/aio_posix.cpp`**

- `pyl`：`entry_drop` ⚠、`fd_rearm` ⚠、`posix_dispatch_ready` ⚠、`posix_ready_emit` ⚠、`rdy_want`、`wake_drain`、`wake_init`、`watch_attach` ⚠、`watch_detach` ⚠

**`src/core/bigint.cpp`**

- `pyl`：`bi_as_u64`、`bi_canonical` ⚠、`bi_cmp_i64`、`bi_fill_be` ⚠、`bi_from_base` ⚠、`bi_from_dec` ⚠、`bi_from_i64` ⚠、`bi_from_int_literal` ⚠ λ、`bi_from_mag` ⚠、`bi_from_mag_bytes` ⚠、`bi_from_u64` ⚠、`bi_mag_bytes` ⚠、`bi_muladd_limbs`、`bi_muladd_limbs128`、`bi_of_value` ⚠、`bi_to_base_str` ⚠、`bi_to_double` ⚠、`bi_to_str` ⚠、`big_arith` ⚠ λ、`big_bitwise` ⚠ λ、`big_bitwise_op` ⚠、`big_bnot` ⚠、`big_pow_i` ⚠、`big_shift` ⚠、`lit_digit`
- `pyl::(匿名命名空间)`：`add_into`、`bi_alloc` ⚠、`bi_as_i64_signed`、`bi_bitlen`、`bi_conv_too_big` ⚠、`bi_is_zero`、`bi_to_bits` ⚠、`bi_trim`、`bits_to_bi` ⚠、`dc_divmod` ⚠、`dc_divmod_rec` ⚠、`limb_slice` ⚠、`signed_divmod` ⚠、`u_bits` ⚠、`uadd` ⚠、`ucmp`、`udivmod` ⚠、`umul` ⚠、`umul_base` ⚠、`umul_kara` ⚠、`umul_small` ⚠、`ushl_bits` ⚠、`ushr_bits` ⚠、`usub` ⚠

**`src/core/channel.cpp`**

- `pyl`：`pyl_channel_unref` ⚠ △、`pyl_thread_unref` ⚠ △、`pyl_threads_note_vm_destroy` ⚠、`pyl_threads_shutdown` ⚠、`rt_register_threads` ⚠
- `pyl::(匿名命名空间)`：`alloc_next_id_locked`、`chan_acquire` ⚠、`chan_find` △、`chan_recv_buf` ⚠ λ、`chan_release` ⚠、`chan_send_buf` ⚠ λ、`chan_wait_ready` ⚠、`cpu_relax`、`fiber_wake_add` ⚠、`fiber_wake_take` ⚠、`mk_chan_handle` ⚠、`n_alive` ⚠、`n_channel` ⚠、`n_close` ⚠、`n_join` ⚠、`n_recv` ⚠、`n_result` ⚠、`n_spawn` ⚠、`n_watch` ⚠、`n_wrap` ⚠、`n_wrap_list` ⚠、`pool_enabled`、`pool_max_workers` ⚠、`safe_deadline_ms` ⚠、`thread_create` ⚠、`thread_detach_impl` △、`thread_find` △、`thread_join_impl`、`thread_joinable_impl` △、`wake_add` ⚠、`wake_take` ⚠
- `pyl::(匿名命名空间)::ChanImpl`：`ChanImpl` ⚠、`~ChanImpl` ⚠ △
- `pyl::(匿名命名空间)::FiberWakeTarget`：`FiberWakeTarget`、`operator=` ⚠、`~FiberWakeTarget` ⚠ △
- `pyl::(匿名命名空间)::MsgBuf`：`MsgBuf`、`operator=`、`~MsgBuf` △
- `pyl::(匿名命名空间)::PoolWorker`：`PoolWorker` ⚠、`~PoolWorker` ⚠
- `pyl::(匿名命名空间)::ThreadImpl`：`ThreadImpl`、`~ThreadImpl` ⚠ △
- `pyl::(匿名命名空间)::ThreadStart`：`~ThreadStart`
- `pyl::(匿名命名空间)::WakeBatch`：`WakeBatch`、`fire` ⚠、`~WakeBatch` ⚠

**`src/core/codec.cpp`**

- `pyl`：`bconv` ⚠、`pref_utf8_like` ⚠、`pyl_boundary_from_u8` ⚠、`pyl_boundary_is_utf8` ⚠、`pyl_boundary_to_u8` ⚠、`pyl_codec_decode` ⚠、`pyl_codec_encode` ⚠、`pyl_codec_tbl_dec`、`pyl_codec_tbl_enc`、`pyl_console_fwrite`、`pyl_console_stream_encoding`、`pyl_enc_is_ascii`、`pyl_enc_is_utf8`、`pyl_preferred_encoding` ⚠ λ、`pyl_utf8_get`
- `pyl::(匿名命名空间)`：`b4_seq`、`codec_err` ⚠、`dec_utf16` ⚠ λ、`dec_utf32` ⚠ λ、`dec_utf8_strict` ⚠、`enc_ascii_latin` ⚠、`enc_lookup`、`enc_utf16` ⚠、`enc_utf32` ⚠、`find_first_nonascii` ⚠、`gb_dec_full`、`gbq_dec`、`gbq_enc`、`iconv_decode` ⚠、`iconv_encode` ⚠、`norm_name`、`parse_errors` ⚠、`posix_iconv_alias`、`put16` ⚠、`put32` ⚠、`put_charref` ⚠、`seq_b4`、`tbl_dec2`、`tbl_decode` ⚠、`tbl_enc2`、`tbl_encode` ⚠、`tbl_of`、`utf8_get`、`utf8_next`、`utf8_put` ⚠
- `pyl::(匿名命名空间)::IconvAuto`：`~IconvAuto`

**`src/core/decimal.cpp`**

- `pyl`：`dec_arith_name`、`dec_bi_from_parsed` ⚠、`dec_ctx_set_current` ⚠、`dec_exc_cls`、`dec_free_mpd`、`dec_hash_int_spec` ⚠、`dec_int_value_pow` ⚠、`dec_map_status`、`dec_mix64`、`dec_mpd_new_checked` ⚠、`dec_mpdctx`、`dec_parse_sci` ⚠、`dec_register_exc`、`dec_to_double` ⚠、`dec_to_int` ⚠、`dec_truthy`、`dec_wrap` ⚠ λ

**`src/core/decimal_internal.h`**

- `pyl`：`dec_as_ctx`、`dec_ptr`
- `pyl::DecParsed`：`DecParsed` ⚠、`~DecParsed`

**`src/core/dylib.cpp`**

- `pyl`：`pyl_dylib_open` ⚠、`pyl_dylib_sym`
- `pyl::(匿名命名空间)`：`lib_norm_path` ⚠
- `pyl::(匿名命名空间)::LibEntry`：`LibEntry`、`~LibEntry`

**`src/core/fiber_event.cpp`**

- `pyl::ExternalEventQueue`：`clear` ⚠、`close` ⚠ △、`dropped` ⚠、`pop` ⚠、`pop_all` ⚠、`push` ⚠、`set_capacity` ⚠、`size` ⚠、`wait_for_event` ⚠ λ、`wait_for_event_indefinite` ⚠ λ、`~ExternalEventQueue` ⚠ △
- `pyl::TimerService`：`add` ⚠、`bubble_down` ⚠、`bubble_up` ⚠、`cancel` ⚠、`next_deadline` ⚠、`now_ns` ⚠、`poll` ⚠、`remove_cancelled` ⚠、`size`

**`src/core/fiber_event.h`**

- `pyl::EventDataDeleter`：`EventDataDeleter`、`operator()` △
- `pyl::EventPayload`：`EventPayload`、`clear`、`operator=`、`~EventPayload` △
- `pyl::ExternalEventQueue`：`ExternalEventQueue` ⚠、`empty_fast` ⚠
- `pyl::FiberEvent`：`FiberEvent`、`operator=`、`~FiberEvent` △
- `pyl::FiberHandle`：`FiberHandle`
- `pyl::FiberMailbox`：`FiberMailbox` ⚠、`clear`、`empty`、`pop` ⚠、`push` ⚠、`~FiberMailbox` △
- `pyl::FiberWaitState`：`FiberWaitState`、`complete`、`operator=`、`~FiberWaitState`
- `pyl::TimerService`：`TimerService`、`~TimerService`
- `pyl::TimerService::TimerEntry`：`TimerEntry`
- `pyl::WaitNode`：`WaitNode`、`operator=`、`~WaitNode`

**`src/core/fiber_worker.cpp`**

- `pyl::FiberWorkerPool`：`FiberWorkerPool` ⚠、`active` ⚠、`completed` ⚠、`on_task_done` ⚠、`peak_queue` ⚠、`pending` ⚠、`rejected` ⚠、`running` ⚠、`set_max_queue` ⚠、`shutdown` ⚠、`start` ⚠ λ、`submit` ⚠、`worker_loop` ⚠ λ、`~FiberWorkerPool` ⚠
- `pyl::(匿名命名空间)::WorkerActiveGuard`：`~WorkerActiveGuard` ⚠

**`src/core/fiber_worker.h`**

- `pyl::FiberWorkerPool::Task`：`Task`

**`src/core/fs_path.h`**

- `pyl`：`fs_fopen`、`fs_fopen_path`、`fs_path_of` ⚠、`fs_path_u8` ⚠

**`src/core/gc.cpp`**

- `pyl`：`gc_alloc_old` ⚠、`gc_alloc_oom_slow` ⚠、`gc_alloc_slow` ⚠、`gc_alloc_tmp` ⚠、`gc_apicheck_note_caller`、`gc_apicheck_value`、`gc_arr_grow` ◇、`gc_backedge_clear`、`gc_backedge_state` λ、`gc_barrier_slow` ⚠、`gc_barrier_value` ⚠、`gc_block_alloc` ⚠ ◇、`gc_block_alloc_checked` ⚠、`gc_block_free` ⚠ ◇、`gc_block_grow` ⚠ ◇、`gc_block_grow_checked` ⚠、`gc_bump_addr_epoch`、`gc_bump_young_epoch`、`gc_clear_all_ics` λ、`gc_desc_flags`、`gc_dirty_chunks_dict`、`gc_dirty_chunks_instance`、`gc_dirty_chunks_list`、`gc_due_slow` ⚠、`gc_ensure_registry`、`gc_heap_create` ⚠、`gc_immix_owns`、`gc_install_hooks`、`gc_is_finalizable` ⚠、`gc_major_budget`、`gc_make_exception` ⚠、`gc_note_dead` ⚠ △、`gc_note_instance_finalizable` ⚠、`gc_note_major_end` ⚠ △、`gc_obj_uid` ⚠、`gc_obj_uid_peek`、`gc_on_collection_end` ⚠ △、`gc_on_object_moved` △、`gc_on_weak_clear` △、`gc_pool_fits`、`gc_real_old`、`gc_real_total`、`gc_real_young`、`gc_refresh_breaker`、`gc_register_builtins_static`、`gc_register_heap_types`、`gc_register_type`、`gc_registry_init`、`gc_registry_missing`、`gc_relocate_fixup` △、`gc_retrace_atomic` ⚠ △、`gc_revive_interned_str`、`gc_sat_add`、`gc_trace_extra_roots` ⚠ △、`gc_track_coroutine` ⚠、`gc_traverse_adapter` ⚠ △、`gc_type_movable`、`gc_uid_clear` ◇、`gc_uid_erase` △、`gc_uid_grow`、`gc_uid_hash`、`gc_uid_insert_raw` △、`gc_uid_make_room`、`gc_uid_move` △、`gc_uid_rehash_to` ◇、`gc_uid_slot`、`gc_update_major_trigger`、`gc_update_thresholds` ⚠、`pyl_gc_disable`、`pyl_gc_enable`、`pyl_gc_get_major_policy`、`pyl_gc_get_young` ⚠、`pyl_gc_is_disabled`、`pyl_gc_set_major_policy`、`pyl_gc_set_minor_pct` ⚠、`pyl_gc_set_old_limit`、`pyl_gc_set_stepmul_pct`、`pyl_gc_set_young` ⚠、`pyl_gc_set_young_auto`、`pyl_gc_set_young_fill` ⚠、`pyl_realloc_checked` ⚠ ◇
- `pyl::GcBreakerGuard`：`GcBreakerGuard`、`~GcBreakerGuard`

**`src/core/gc_finalize.cpp`**

- `pyl`：`gc_before_sweep` ⚠ △、`gc_free_array` ⚠ △、`gc_free_bytearray` ⚠ △、`gc_free_bytesio` △、`gc_free_channel` ⚠ △、`gc_free_decimal` △、`gc_free_deque` ⚠ △、`gc_free_dict` ⚠ △、`gc_free_file` △、`gc_free_list` ⚠ △、`gc_free_lru` ⚠ △、`gc_free_memview` △、`gc_free_monitor` △、`gc_free_natiter` △、`gc_free_none` △、`gc_free_proto` ⚠ △ ◇、`gc_free_regex` △、`gc_free_shape` ⚠ △、`gc_free_shared` ⚠ △、`gc_free_stringio` △、`gc_free_thread` ⚠ △、`weak_pending_push`

**`src/core/gc_internal.h`**

- `pyl`：`gc_mark_obj` ⚠ △、`gc_mark_value` ⚠ △、`gc_pf_free` △ ◇、`gc_registry_abort` △、`mark_obj_gray` ⚠ △

**`src/core/gc_traverse.cpp`**

- `pyl`：`gc_dirty_visit_dict` ⚠ △、`gc_dirty_visit_instance` ⚠ △、`gc_dirty_visit_list` ⚠ △、`gc_mark_abi_handles` ⚠ △、`gc_mark_posts_cb` ⚠ △、`gc_mark_roots` ⚠ △、`gc_rescan_coroutines_minor` ⚠ △ λ、`gc_shrink_suspended_stacks` ⚠ △、`gc_trav_bound` ⚠ △、`gc_trav_coroutine` ⚠ △、`gc_trav_datetime` ⚠ △、`gc_trav_decctx` ⚠ △、`gc_trav_defaultdict` ⚠ △、`gc_trav_deque` ⚠ △、`gc_trav_dict` ⚠ △、`gc_trav_dictview` ⚠ △、`gc_trav_file` ⚠ △、`gc_trav_frame` ⚠ △、`gc_trav_function` ⚠ △、`gc_trav_instance` ⚠ △、`gc_trav_iter` ⚠ △、`gc_trav_list` ⚠ △、`gc_trav_lru` ⚠ △、`gc_trav_mappingproxy` ⚠ △、`gc_trav_memview` ⚠ △、`gc_trav_module` ⚠ △、`gc_trav_monitor` ⚠ △、`gc_trav_natiter` ⚠ △、`gc_trav_native` ⚠ △、`gc_trav_none` △、`gc_trav_partial` ⚠ △、`gc_trav_plugin` ⚠ △、`gc_trav_proto` ⚠ △、`gc_trav_regex` ⚠ △、`gc_trav_rematch` ⚠ △、`gc_trav_set` ⚠ △、`gc_trav_shape` ⚠ △、`gc_trav_slice` ⚠ △、`gc_trav_super` ⚠ △、`gc_trav_tuple` ⚠ △、`gc_trav_type` ⚠ △、`gc_trav_upval` ⚠ △、`gc_trav_weakref` ⚠ △、`gc_trav_wrapper` ⚠ △

**`src/core/net_sync.cpp`**

- `pyl`：`blocking_sock`、`net_close_fd`、`net_ensure_init`、`net_is_eintr`、`net_resolve`、`pyl_net_accept`、`pyl_net_close`、`pyl_net_connect`、`pyl_net_listen`、`pyl_net_recv`、`pyl_net_send`

**`src/core/obj_attr_get.cpp`**

- `pyl`：`descr_readonly_field` ⚠、`func_slot_attr` ⚠、`func_slot_value` ⚠、`pyl_native_doc`、`type_delattr_default` ⚠ λ、`type_is_static`、`type_setattr_default` ⚠ λ、`type_slot_write` ⚠

**`src/core/obj_attr_lookup.cpp`**

- `pyl`：`attrs_name_dict`、`attrs_name_traceback`、`bind_method` ⚠、`builtin_clsdict_lookup` ⚠、`descr_dunder` ⚠、`descr_native_payload`、`dict_has_str_readonly` ⚠、`inst_attr_get` ⚠、`prim_kind`、`pyl_descr_cache_get` ⚠ λ、`pyl_descr_kind` ⚠、`pyl_inst_attr_get` ⚠、`pyl_inst_attr_get_internal` ⚠、`pyl_lookup_attr` ⚠ λ、`pyl_prim_kind`、`pyl_super_method_lookup` ⚠ λ、`pyl_type_custom_hook` ⚠、`pyl_type_has_custom_delattr` ⚠、`pyl_type_has_custom_getattribute` ⚠、`pyl_type_has_custom_setattr` ⚠、`pyl_type_has_finalizer` ⚠、`pyl_type_name`、`type_attr_slot` ⚠、`type_find_attr` ⚠、`type_find_attr_cached` ⚠ λ、`type_find_attr_owner` ⚠、`type_refresh_descr_flags` ⚠、`type_refresh_hooks` ⚠

**`src/core/obj_compare.cpp`**

- `pyl`：`bi_cmp_double_nothrow`、`cmp_depth_enter` ⚠、`cmp_i64_dbl`、`exact_delitem_fast` ⚠、`exact_eq_fast` ⚠、`exact_getitem_fast` ⚠、`exact_hash_fast` ⚠、`exact_int_index`、`exact_leaf`、`exact_len_fast` ⚠、`exact_numeric_eq`、`exact_scalar_leaf`、`exact_setitem_fast` ⚠、`exact_str_bytes_leaf`、`exact_truthy_fast`、`is_cmpkey_value`、`payload_for_eq` ⚠、`payload_for_order` ⚠、`pyl_identity_hash` ⚠、`pyl_payload`、`pyl_str_try_getitem` ⚠、`str_getitem_index` ⚠
- `pyl::CmpDepthGuard`：`~CmpDepthGuard`

**`src/core/obj_containers.cpp`**

- `pyl`：`file_stream`、`file_text_encoding` ⚠、`inst_ensure_ext` ⚠、`inst_set_host_type` ⚠、`inst_set_payload` ⚠、`inst_slots_reserve` ⚠、`list_extend_bulk` ⚠ λ、`list_grow` ⚠、`list_init`、`list_items_inline`、`list_push_slow` ⚠、`list_reserve` ⚠、`pyl_discard_lazy_traceback` ⚠、`pyl_has_lazy_traceback`、`pyl_len_val` ⚠、`pyl_new_dict` ⚠、`pyl_new_dict_old` ⚠、`pyl_new_dict_tmp` ⚠、`pyl_new_dictview` ⚠、`pyl_new_file` ⚠、`pyl_new_list` ⚠、`pyl_new_list_n` ⚠、`pyl_new_list_tmp` ⚠、`pyl_new_mappingproxy` ⚠、`pyl_new_range` ⚠、`pyl_new_set` ⚠、`pyl_new_set_tmp` ⚠、`pyl_new_slice` ⚠、`pyl_new_tuple` ⚠、`pyl_new_tuple_n` ⚠、`range_count`

**`src/core/obj_dict.cpp`**

- `pyl`：`dict_after_delete`、`dict_clear` ⚠、`dict_clone_plain` ⚠、`dict_del_at` ⚠、`dict_del_plain`、`dict_del_str_impl` ⚠、`dict_del_str_internal` ⚠、`dict_entries_bytes`、`dict_entries_inline`、`dict_fast_eq` ⚠、`dict_fast_hash` ⚠、`dict_fast_key_kind`、`dict_fill_keys_plain` ⚠、`dict_find_index_plain`、`dict_find_index_str_impl` ⚠、`dict_find_index_str_internal` ⚠、`dict_get_plain`、`dict_get_str_internal` ⚠、`dict_get_str_join_view` ⚠、`dict_get_str_view` ⚠、`dict_grow_cap`、`dict_guard_tombs` ⚠、`dict_hash_plain_fast` ⚠、`dict_index_inline`、`dict_init_inline`、`dict_key_copyable`、`dict_key_plain`、`dict_keys_homogeneous_fast`、`dict_make_generic` ⚠、`dict_memo`、`dict_pop_fast` ⚠、`dict_probe_str` ⚠、`dict_probe_str_parts` ⚠ λ、`dict_rehash` ⚠、`dict_reserve` ⚠、`dict_set_str_impl` ⚠、`dict_set_str_internal` ⚠、`dict_setdefault_plain_fast` ⚠、`dict_tomb_slot` ⚠、`dict_trim_tail`、`dict_try_del_fast` ⚠、`dict_try_get_fast` ⚠、`dict_try_has_fast` ⚠、`dict_try_put_fast` ⚠、`dict_try_set_fast` ⚠、`dict_try_setdefault_fast` ⚠、`dict_upsert_plain` ⚠、`hash_int_double_big`、`hash_plain` ⚠、`key_needs_memo`

**`src/core/obj_iter.cpp`**

- `pyl`：`exc_is`、`iter_builtin_next` ⚠、`pyl_iter_fast_builtin`、`pyl_iter_fast_step` ⚠

**`src/core/obj_memview.cpp`**

- `pyl`：`enc_utf_xm`、`file_rbuf_fill`、`file_readline_block` ⚠、`file_readline_value` ⚠、`mv_check_live` ⚠、`mv_contig_of`、`mv_derive` ⚠、`mv_dim_offset` ⚠、`mv_double_to_half`、`mv_elem1`、`mv_elem_ptr` ⚠、`mv_flat_addr`、`mv_getset` ⚠、`mv_half_to_double`、`mv_hash_bytes` ⚠、`mv_is_ellipsis` ⚠、`mv_itemsize_of`、`mv_load_int`、`mv_of`、`mv_pack_int` ⚠、`mv_store_int`、`mv_unpack_one` ⚠、`pyl_buffer_view` ⚠、`pyl_new_shared_byte_view` ⚠、`pyl_new_shared_view` ⚠、`shared_make_view` ⚠

**`src/core/obj_primitives.cpp`**

- `pyl`：`bytearray_check_resize` ⚠、`bytearray_push` ⚠、`bytearray_reserve` ⚠、`bytes_content_cmp`、`bytes_content_eq` ⚠、`pyl_bytes_concat` ⚠、`pyl_float`、`pyl_int` ⚠、`pyl_new_bytearray` ⚠、`pyl_str_byte_to_cp_vm` ⚠、`pyl_str_cp_to_byte_vm` ⚠、`pyl_str_cplen_vm` ⚠、`pyl_str_pos_check`、`pyl_str_pos_clear` ⚠、`pyl_str_pos_enable` ⚠、`pyl_str_pos_erase` ⚠ △、`pyl_str_pos_offsets`、`str_cplen_slow` ⚠、`str_pos_ensure_stride` ⚠、`str_pos_hash`、`str_pos_insert` ⚠、`str_pos_make_room` ⚠、`str_pos_offs_bytes`、`str_pos_offs_count`、`str_pos_rehash_to` ⚠、`str_pos_slot`、`utf8_decode`、`v_as_double` ⚠、`v_as_double_chk` ⚠、`v_as_int64`、`v_is_int_kind`、`v_is_num`

**`src/core/obj_slice.cpp`**

- `pyl`：`bytearray_del_slice` ⚠ λ、`cp_copy`、`list_del_slice` ⚠、`pyl_slice_get_fast` ⚠、`pyl_slice_indices` ⚠、`slice_bounds` ⚠、`slice_bounds_fast`、`slice_container` ⚠ λ、`slice_count`、`slice_opt_int`、`slice_reclamp`、`slice_str_core_fast` ⚠ λ
- `pyl::bslab_release_guard`：`bslab_release_guard`、`release`、`~bslab_release_guard` ⚠

**`src/core/obj_subscript.cpp`**

- `pyl`：`arr_del_slice_impl` ⚠ λ

**`src/core/object_internal.h`**

- `pyl`：`dunder_name`、`mix64`、`mp_unwrap`、`v_is_mappingproxy`

**`src/core/repr.cpp`**

- `pyl`：`bytes_escape` ⚠、`dunder_text` ⚠、`repr_active_push`、`str_escape` ⚠、`uni_is_cf`、`uni_printable`
- `pyl::ReprActive`：`ReprActive`
- `pyl::ReprActivePop`：`~ReprActivePop`
- `pyl::ReprActiveScope`：`ReprActiveScope`、`~ReprActiveScope`

**`src/core/serialize.cpp`**

- `pyl`：`pyl_ser_register` ⚠、`pyl_ser_registry` ⚠、`ser_registry` ⚠
- `pyl::(匿名命名空间)`：`arr_canon_width`、`host_is_le` λ、`load_native_u64`、`ser_bi_as_i64`、`store_native_u64`、`type_qual_parts` ⚠、`utf8_valid_payload`
- `pyl::(匿名命名空间)::MemoTable`：`MemoTable`、`enable`、`find`、`grow` ⚠、`hash_ptr`、`place`、`put` ⚠、`release`、`~MemoTable`
- `pyl::(匿名命名空间)::SerDec`：`SerDec`、`as_class` ⚠、`byte` ⚠、`cap_len`、`charge_alloc` ⚠、`check_version` ⚠、`class_at` ⚠、`count_le_rem` ⚠、`fail` ⚠、`find_class` ⚠、`fnv1a`、`len32` ⚠、`setstate_of` ⚠、`suffix_class` ⚠、`uleb32` ⚠、`uleb64` ⚠、`zigzag` ⚠、`~SerDec`
- `pyl::(匿名命名空间)::SerDec::ClsEnt`：`ClsEnt`
- `pyl::(匿名命名空间)::SerDec::HookEnt`：`HookEnt`
- `pyl::(匿名命名空间)::SerEnc`：`SerEnc`、`emit_memo_get` ⚠、`enc_array` ⚠、`fail_type` ⚠、`put_len` ⚠、`put_raw` ⚠、`put_u64le` ⚠、`put_uleb` ⚠、`put_zigzag` ⚠、`~SerEnc` ⚠
- `pyl::(匿名命名空间)::SerEnc::TypeHookEnt`：`TypeHookEnt`

**`src/core/shape.cpp`**

- `pyl`：`pyl_inst_materialize` ⚠、`shape_child` ⚠、`shape_find_slot` ⚠、`shape_root_for` ⚠
- `pyl::(匿名命名空间)`：`shape_alloc` ⚠

**`src/core/strconv.cpp`**

- `pyl`：`dbl_repr` ⚠、`dbl_repr_to` ⚠、`fix_locale_decimal`、`fmt_buf` ⚠、`fmt_double_fast` ⚠、`int64_to_dec_buf`、`int_to_str` ⚠、`num_underscores_ok` λ、`pct_put_double` ⚠、`pct_put_int` ⚠、`pyl_i64_to_dec_buf`、`str_prec_cut`、`str_to_double` ⚠ λ、`str_to_double_l10n` ⚠、`str_to_int64` λ

**`src/core/strfind.h`**

- `pyl::strfind`：`adaptive_find`、`bloom_add`、`bloom_test`、`count_char`、`count_char_no_maxcount` ⚠、`default_find`、`default_rfind`、`factorize`、`fastsearch` ⚠、`find_char` ⚠、`lex_search`、`needle_short_by_cps`、`preprocess`、`rfind_char` ⚠、`rfind_single_cp` ⚠、`single_cp_needle_len`、`two_way`、`two_way_count`、`two_way_find`

**`src/core/string.cpp`**

- `pyl`：`pyl_rid_name`、`pyl_str_alloc` ⚠、`pyl_str_cp_to_byte`、`pyl_str_finalize`、`pyl_str_fmt` ⚠、`pyl_str_new` ⚠、`pyl_str_new_ascii` ⚠、`pyl_str_new_ascii_raw` ⚠、`pyl_str_new_nonascii_seg` ⚠、`pyl_str_new_single` ⚠、`pyl_str_raw` ⚠、`sb_grow` ⚠、`str_char_cached`、`str_char_store`、`str_ident_like`、`strtab_find`、`strtab_grow` ⚠ ◇、`strtab_probe`、`strtab_remove` △
- `pyl::StrBuf`：`finish` ⚠、`free_buf` ⚠、`need` ⚠、`printfmt` ⚠、`put` ⚠、`putc1` ⚠

**`src/core/thread_shared.h`**

- `pyl`：`ts_kind_name`

**`src/core/thread_shared_internal.h`**

- `pyl`：`align_up64`、`ts_cpu_pause`、`ts_q_deq_ptr`、`ts_q_enq_ptr`、`ts_q_pop_seq_ptr`、`ts_q_push_seq_ptr`、`ts_q_slot`、`ts_q_slot_data`、`ts_q_waiters_c_ptr`、`ts_q_waiters_p_ptr`、`ts_region_of`、`ts_seq_committing`、`ts_seq_free`、`ts_seq_ready`、`ts_seq_reserved`
- `pyl::TsRegistry`：`TsRegistry` △
- `pyl::TsSlotGuard`：`TsSlotGuard`、`disarm`、`~TsSlotGuard` ⚠
- `pyl::TsTimeout`：`TsTimeout`
- `pyl::TsWaitPark`：`TsWaitPark` ⚠、`~TsWaitPark` ⚠ △
- `pyl::TsBarrierCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsConditionCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsCounterCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsEventCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsLatchCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsMutexCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsRecursiveMutexCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsRwLockCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsSemaphoreCtrl* pyl`：`ts_ctrl_of`
- `pyl::TsSpinLockCtrl* pyl`：`ts_ctrl_of`

**`src/core/ts_buffer_array.cpp`**

- `pyl`：`m_ts_add_i64` ⚠、`m_ts_arr_add` ⚠、`m_ts_arr_cas<…>` ⚠ λ、`m_ts_arr_load` ⚠、`m_ts_cas_i64` ⚠、`m_ts_exchange_i64` ⚠、`m_ts_fill` ⚠、`m_ts_load_f64` ⚠、`m_ts_load_i32` ⚠、`m_ts_load_i64` ⚠、`m_ts_read` ⚠、`m_ts_store_f64` ⚠、`m_ts_store_i32` ⚠、`m_ts_store_i64` ⚠、`m_ts_write` ⚠、`n_ts_create_array` ⚠、`n_ts_create_buffer` ⚠、`ts_arr_index` ⚠、`ts_buf_ptr` ⚠

**`src/core/ts_core.cpp`**

- `pyl`：`n_ts_attach` ⚠、`n_ts_open` ⚠、`n_ts_region_id` ⚠、`n_ts_stats<…>` ⚠ λ、`n_ts_unlink` ⚠、`pyl_thread_shared_clear_shutdown` ⚠、`pyl_thread_shared_getattr` ⚠、`pyl_thread_shared_new_owner_token`、`pyl_thread_shared_owner_token`、`pyl_thread_shared_region_release` ⚠ △、`pyl_thread_shared_shutdown` ⚠、`rt_register_thread_shared` ⚠、`rt_register_thread_shared_methods` ⚠、`ts_alloc_region` ⚠、`ts_apply_kw` ⚠、`ts_apply_one_kw` ⚠、`ts_bytes_arg` ⚠、`ts_detach_dead_locked` ⚠ △、`ts_free_region` △、`ts_get_kw` ⚠、`ts_get_park` ⚠、`ts_handle_clear`、`ts_handle_fill`、`ts_kind_attr_name`、`ts_name_arg` ⚠、`ts_need_str` ⚠、`ts_os_wait_u32`、`ts_os_wake_u32_all`、`ts_parse_timeout` ⚠、`ts_reg` ⚠ △、`ts_register_region` ⚠、`ts_reject_other_kw` ⚠、`ts_self_is_map`、`ts_self_obj_impl` ⚠、`ts_sync_acquire_args` ⚠、`ts_sync_check_call` ⚠、`ts_sync_timeout_arg` ⚠、`ts_tc_ok`

**`src/core/ts_map.cpp`**

- `pyl`：`m_ts_map_add_f32` ⚠、`m_ts_map_add_f64` ⚠、`m_ts_map_add_i16` ⚠、`m_ts_map_add_i32` ⚠、`m_ts_map_add_i64` ⚠、`m_ts_map_add_i8` ⚠、`m_ts_map_add_u16` ⚠、`m_ts_map_add_u32` ⚠、`m_ts_map_add_u64` ⚠、`m_ts_map_add_u8` ⚠、`m_ts_map_clear` ⚠、`m_ts_map_contains` ⚠、`m_ts_map_delete` ⚠、`m_ts_map_items` ⚠、`m_ts_map_keys` ⚠、`m_ts_map_load_f32` ⚠、`m_ts_map_load_f64` ⚠、`m_ts_map_load_i16` ⚠、`m_ts_map_load_i32` ⚠、`m_ts_map_load_i64` ⚠、`m_ts_map_load_i8` ⚠、`m_ts_map_load_u16` ⚠、`m_ts_map_load_u32` ⚠、`m_ts_map_load_u64` ⚠、`m_ts_map_load_u8` ⚠、`m_ts_map_put` ⚠、`m_ts_map_size` ⚠、`m_ts_map_store_f32` ⚠、`m_ts_map_store_f64` ⚠、`m_ts_map_store_i16` ⚠、`m_ts_map_store_i32` ⚠、`m_ts_map_store_i64` ⚠、`m_ts_map_store_i8` ⚠、`m_ts_map_store_u16` ⚠、`m_ts_map_store_u32` ⚠、`m_ts_map_store_u64` ⚠、`m_ts_map_store_u8` ⚠、`m_ts_map_values` ⚠、`n_ts_create_map` ⚠、`pyl_thread_shared_map_contains` ⚠、`pyl_thread_shared_map_count` ⚠、`pyl_thread_shared_map_del` ⚠、`pyl_thread_shared_map_set` ⚠、`ts_f32_get`、`ts_f32_put`、`ts_f64_get`、`ts_f64_put`、`ts_le_get`、`ts_le_put`、`ts_map_alloc_locked`、`ts_map_arena_off`、`ts_map_bucket`、`ts_map_bytes_arg` ⚠、`ts_map_clear_locked`、`ts_map_del_locked`、`ts_map_find_locked`、`ts_map_free_locked`、`ts_map_from_value` ⚠、`ts_map_hash`、`ts_map_list_impl` ⚠、`ts_map_num_add_impl` ⚠、`ts_map_num_load_impl` ⚠、`ts_map_num_store_impl` ⚠、`ts_map_set_locked`、`ts_mask_width`、`ts_sext`、`ts_u64_arg` ⚠
- `pyl::TsMapLock`：`TsMapLock` ⚠、`~TsMapLock` ⚠

**`src/core/ts_queue.cpp`**

- `pyl`：`m_ts_abort` ⚠、`m_ts_commit` ⚠、`m_ts_empty` ⚠、`m_ts_full` ⚠、`m_ts_qsize` ⚠、`m_ts_release` ⚠、`m_ts_slot_view` ⚠、`m_ts_token_state` ⚠、`n_ts_create_queue` ⚠、`pyl_ts_internal_queue_create` ⚠、`pyl_ts_internal_queue_destroy` ⚠ △、`pyl_ts_internal_queue_pop` ⚠、`pyl_ts_internal_queue_push` ⚠、`ts_internal_fake_obj`、`ts_make_slot_tuple` ⚠、`ts_parse_token` ⚠、`ts_q_acquire_try` ⚠、`ts_q_commit_pos` ⚠、`ts_q_counts` ⚠、`ts_q_notify_consumers` ⚠、`ts_q_notify_producers` ⚠、`ts_q_release_pos` ⚠、`ts_q_reserve_try` ⚠

**`src/core/ts_sync.cpp`**

- `pyl`：`m_ts_sync_barrier_broken` ⚠、`m_ts_sync_barrier_parties` ⚠、`m_ts_sync_barrier_reset` ⚠、`m_ts_sync_cond_lock` ⚠、`m_ts_sync_cond_notify` ⚠、`m_ts_sync_cond_notify_all` ⚠、`m_ts_sync_counter_add` ⚠、`m_ts_sync_counter_cas` ⚠、`m_ts_sync_counter_exchange` ⚠、`m_ts_sync_counter_load` ⚠、`m_ts_sync_counter_store` ⚠、`m_ts_sync_event_clear` ⚠、`m_ts_sync_event_is_set` ⚠、`m_ts_sync_event_set` ⚠、`m_ts_sync_latch_count` ⚠、`m_ts_sync_latch_count_down` ⚠、`m_ts_sync_mutex_locked` ⚠、`m_ts_sync_mutex_release` ⚠、`m_ts_sync_recursive_locked` ⚠、`m_ts_sync_recursive_release` ⚠、`m_ts_sync_rw_read_release` ⚠、`m_ts_sync_rw_write_release` ⚠、`m_ts_sync_sem_release` ⚠、`m_ts_sync_sem_value` ⚠、`m_ts_sync_spin_locked` ⚠、`m_ts_sync_spin_release` ⚠、`n_ts_create_barrier` ⚠、`n_ts_create_condition` ⚠、`n_ts_create_counter` ⚠、`n_ts_create_event` ⚠、`n_ts_create_latch` ⚠、`n_ts_create_mutex` ⚠、`n_ts_create_recursive_mutex` ⚠、`n_ts_create_rwlock` ⚠、`n_ts_create_semaphore` ⚠、`n_ts_create_spinlock` ⚠、`ts_cond_bound_release` ⚠、`ts_sync_alloc_begin` ⚠、`ts_sync_alloc_finish` ⚠、`ts_sync_event_self` ⚠
- `pyl::TsBarrierWaitGuard<pyl::TsWaitPark>`：`~TsBarrierWaitGuard` ⚠
- `pyl::TsCondWaiterGuard<pyl::TsWaitPark>`：`~TsCondWaiterGuard` ⚠
- `pyl::TsRwWriteGuard<pyl::TsWaitPark>`：`~TsRwWriteGuard` ⚠

**`src/core/unicase.cpp`**

- `pyl`：`pyl_uni_case_cased`、`pyl_uni_case_islower`、`pyl_uni_case_istitle`、`pyl_uni_case_isupper`、`pyl_uni_id_continue`、`pyl_uni_id_start`、`pyl_uni_lower1`、`pyl_uni_lower_full`、`pyl_uni_lower_mapped`、`pyl_uni_title1`、`pyl_uni_title_full`、`pyl_uni_upper1`、`pyl_uni_upper_full`、`pyl_uni_upper_mapped`
- `pyl::(匿名命名空间)`：`exc_lookup`、`flag_lookup`、`full_lookup`、`seg_lookup`
- `pyl::(匿名命名空间)::CaseMappedBits`：`CaseMappedBits`、`set`

**`src/core/zip.cpp`**

- `pyl`：`pyl_zip_destroy`、`pyl_zip_extract` ⚠ λ、`pyl_zip_locate` ⚠、`pyl_zip_read_entry` ⚠、`rt_register_zip` ⚠、`zip_cached_file_ok` ⚠、`zip_entry_name_ok`
- `pyl::ZipDataGuard`：`~ZipDataGuard` ⚠
- `pyl::(匿名命名空间)`：`extract_entry` ⚠、`get_reader` ⚠、`read_entry_at` ⚠、`z_arg_str` ⚠、`z_reg_native` ⚠、`zip_dyn_write` ⚠、`zip_name_str` ⚠、`zip_reader_close`、`zn_close` ⚠、`zn_read` ⚠、`zn_read_at` ⚠、`zn_stat` ⚠、`zn_wadd` ⚠、`zn_wbegin` ⚠、`zn_wend` ⚠、`zstate` ⚠
- `pyl::(匿名命名空间)::ZipArc`：`ZipArc`
- `pyl::(匿名命名空间)::ZipDynBuf`：`ZipDynBuf`、`~ZipDynBuf` ⚠
- `pyl::(匿名命名空间)::ZipState`：`ZipState`、`~ZipState`

**`src/host/pylua_api.cpp`**

- `pylua::Engine`：`reg_on` ⚠、`release_raw`、`roots` ⚠、`set_error`、`set_error_str`

**`src/host/pylua_api.h`**

- `pylua::Engine::HostLandGuard`：`HostLandGuard`
- `pylua::ScriptError`：`ScriptError` ⚠、`~ScriptError` ⚠

**`src/jit/jit_arm64.cpp`**

- `pyl::jit`：`jit_ir_emit_arm64` ⚠
- `pyl::jit::(匿名命名空间)::Arm64Emitter`：`add_bail` ⚠、`bail_if` ⚠、`canon_fpr` ⚠、`emit` ⚠ λ、`emit_wb_call` ⚠、`load_fpr` ⚠、`load_gpr` ⚠、`spill_disp`、`store_fpr` ⚠、`store_gpr` ⚠、`~Arm64Emitter`

**`src/jit/jit_arm64_asm.h`**

- `pyl::jit::(匿名命名空间)::pyl::jit_arm64`：`map_x86_fpr`、`map_x86_gpr`
- `pyl::jit::(匿名命名空间)::pyl::jit_arm64::Arm64Asm`：`add_ri12` ⚠、`add_rrr` ⚠、`and_rrr` ⚠、`asr_ri` ⚠、`asrv_rrr` ⚠、`b_label` ⚠、`bcond_label` ⚠、`bind_label` ⚠、`blr` ⚠、`cbz` ⚠、`cmp_rr` ⚠、`emit32` ⚠、`emit_add_disp` ⚠、`eor_rrr` ⚠、`fabs` ⚠、`fadd` ⚠、`fcmp` ⚠、`fdiv` ⚠、`fmov_dd` ⚠、`fmov_dx` ⚠、`fmov_xd` ⚠、`fmul` ⚠、`fneg` ⚠、`fsub` ⚠、`ldp_off` ⚠、`ldp_post` ⚠、`ldr16z` ⚠、`ldr32` ⚠、`ldr64` ⚠、`ldr64_idx` ⚠、`ldr8z` ⚠、`ldr_d` ⚠、`lsl_ri` ⚠、`lslv_rrr` ⚠、`lsr_ri` ⚠、`mov_from_sp` ⚠、`mov_i64` ⚠、`mov_rr` ⚠、`mul_rrr` ⚠、`mvn_rr` ⚠、`neg_rr` ⚠、`new_label` ⚠、`orr_rrr` ⚠、`resolve` ⚠、`ret` ⚠、`scvtf` ⚠、`sdiv_rrr` ⚠、`smulh_rrr` ⚠、`stp_off` ⚠、`stp_pre` ⚠、`str32` ⚠、`str64` ⚠、`str64_idx` ⚠、`str8` ⚠、`str_d` ⚠、`sub_ri12` ⚠、`sub_rrr` ⚠、`tst_rr` ⚠、`~Arm64Asm`

**`src/jit/jit_compile.cpp`**

- `pyl::jit`：`jit_ir_compile_bridge` ⚠、`jit_ir_compile_loop` ⚠

**`src/jit/jit_frontend.cpp`**

- `pyl::jit`：`jit_ir_build_bridge` ⚠、`jit_ir_build_loop` ⚠
- `pyl::jit::(匿名命名空间)`：`can_inline_proto_body`、`fcmp_to_cond`、`ic_live`、`is_fcmp`、`is_kop`、`jit_val_is_young_movable`、`k_dbl`、`k_int`、`match_builtin_native`、`resolve_call_target`
- `pyl::jit::(匿名命名空间)::CallTarget`：`CallTarget`
- `pyl::jit::(匿名命名空间)::IRBuilder`：`as_dbl` ⚠、`as_int` ⚠、`as_val` ⚠、`build` ⚠ λ、`build_bridge` ⚠、`emit_body` ⚠、`emit_fits48` ⚠、`make_snap` ⚠、`propagate_reg_types`、`scan_straight` λ

**`src/jit/jit_ir.h`**

- `pyl::jit`：`ir_has_deopt_snap`
- `pyl::jit::IRFunc`：`IRFunc`、`emit` ⚠、`operator=`、`~IRFunc`
- `pyl::jit::IRInst`：`IRInst`
- `pyl::jit::IROptStats`：`IROptStats`
- `pyl::jit::IRSnapshot`：`IRSnapshot`、`~IRSnapshot`
- `pyl::jit::IRVTuple`：`IRVTuple`、`~IRVTuple`
- `pyl::jit::JitCompiledOut`：`JitCompiledOut`、`~JitCompiledOut`
- `pyl::jit::JitCtx`：`JitCtx`
- `pyl::jit::RegAllocResult`：`RegAllocResult`、`~RegAllocResult`
- `pyl::jit::RegLoc`：`RegLoc`

**`src/jit/jit_opt.cpp`**

- `—`：`_ZZN3pyl3jit12_GLOBAL__N_18pass_dceERNS0_6IRFuncEENK3$_0clIS4_EEvRT_j` ⚠
- `pyl::jit`：`jit_ir_optimize` ⚠
- `pyl::jit::(匿名命名空间)`：`clamp_i64`、`clone_snap` ⚠、`is_cse_eligible`、`is_guard_op`、`pass_dce` ⚠、`pass_gvn_licm` ⚠ λ、`pass_intbounds` ⚠、`pass_list_strat_elision` ⚠、`pass_loop_peeling` ⚠ λ

**`src/jit/jit_regalloc.cpp`**

- `pyl::jit`：`jit_ir_regalloc` ⚠ λ

**`src/jit/jit_x64.cpp`**

- `pyl::jit`：`jit_ir_emit_x64` ⚠
- `pyl::jit::(匿名命名空间)::X64Emitter`：`add_bail` ⚠、`bail_if` ⚠、`canon_xmm` ⚠、`emit` ⚠ λ、`emit_phi_moves` ⚠ λ、`emit_wb_call` ⚠、`load_gpr` ⚠、`load_xmm` ⚠、`restore_caller_regs` ⚠、`save_caller_regs` ⚠、`spill_base`、`spill_disp`、`store_gpr` ⚠、`store_xmm` ⚠、`~X64Emitter`

**`src/jit/jit_x64_asm.h`**

- `pyl::jit_x64::X64`：`X64`、`add_rsp` ⚠、`addsd` ⚠、`alu_ri32` ⚠、`alu_rr` ⚠、`and_ri32` ⚠、`bind_label` ⚠、`call_rax` ⚠、`cmp_m8_imm` ⚠、`cmp_ri32` ⚠、`cqo` ⚠、`cvtsi2sd` ⚠、`dec_r` ⚠、`divsd` ⚠、`emit_mem_disp` ⚠、`idiv_r` ⚠、`imul_ri32` ⚠、`imul_rr` ⚠、`inc_r` ⚠、`jcc_label` ⚠、`jmp_label` ⚠、`lea_ri` ⚠、`lea_rr` ⚠、`load16z` ⚠、`load32` ⚠、`load64` ⚠、`load64_idx` ⚠、`load64_rsp` ⚠、`load8z` ⚠、`load8z_idx` ⚠、`modrm` ⚠、`mov_al_imm` ⚠、`mov_ri32` ⚠、`mov_ri32_sext` ⚠、`mov_ri64` ⚠、`mov_ri64_opt` ⚠、`mov_rr` ⚠、`movq_r64_xmm` ⚠、`movq_xmm_r64` ⚠、`movsd_load` ⚠、`movsd_store` ⚠、`movsd_xx` ⚠、`movzx_eax_al` ⚠、`mulsd` ⚠、`neg_r` ⚠、`new_label` ⚠、`not_r` ⚠、`pop` ⚠、`push` ⚠、`resolve` ⚠、`ret` ⚠、`rex` ⚠、`sar_cl` ⚠、`sar_ri8` ⚠、`setcc_al` ⚠、`shl_cl` ⚠、`shl_ri8` ⚠、`shr_cl` ⚠、`shr_ri8` ⚠、`sse_rr` ⚠、`store32` ⚠、`store64` ⚠、`store64_idx` ⚠、`store64_rsp` ⚠、`store8` ⚠、`sub_rsp` ⚠、`subsd` ⚠、`test_al_al` ⚠、`test_rr` ⚠、`u32` ⚠、`u64` ⚠、`u8` ⚠、`ucomisd` ⚠、`xorpd` ⚠、`~X64`

**`src/mm/allocator.cpp`**

- `pyl::mm`：`default_allocator`
- `pyl::mm::(匿名命名空间)`：`mm_default_alloc`

**`src/mm/allocator.h`**

- `pyl::mm::Allocator`：`Allocator`、`alloc` ◆ ◇、`free` ◆ ◇、`realloc` ◆ ◇、`valid` ◆

**`src/mm/conservative.cpp`**

- `pyl::mm`：`conservative_pin_current_stack` ⚠ ◆ △、`conservative_pin_range` ⚠ ◆ △、`conservative_pin_registers_and_stack` ⚠ ◆ △、`current_thread_stack_range` ◆ △、`set_conservative_stack_range_override`
- `pyl::mm::ConservativeStackRangeGuard`：`ConservativeStackRangeGuard`、`~ConservativeStackRangeGuard`

**`src/mm/error.cpp`**

- `pyl::mm`：`throw_pending` ⚠ ◆

**`src/mm/error.h`**

- `pyl::mm::ErrorState`：`ErrorState`、`clear`、`has_pending` ◆ △、`pending_slot` ◆ △、`set_pending` ◆

**`src/mm/gc.cpp`**

- `pyl::mm`：`remark_young_cb` ⚠ ◆ △
- `pyl::mm::Heap`：`Heap` ⚠、`add_conservative_range` ⚠、`add_global_root`、`allocate` ⚠、`allocate_impl` ⚠ ◆、`allocate_nozero_impl` ⚠ ◆、`allocate_old` ⚠、`assert_gc_allowed` ◆ △、`atomic_finish` ⚠ ◆ △ λ、`dirty_eligible` ◆、`dirty_mark_all` ⚠ ◆、`dirty_mark_chunk` ⚠ ◆、`drain_gray_cb` ⚠ ◆ △、`drain_gray_overflow` ⚠ ◆ △ λ、`evacuate` ⚠ ◆ △、`filter_remembered` ⚠ ◆ △、`finalizer_scan_cb` ⚠ ◆ △、`for_each_object`、`for_each_young_object`、`is_finalizer_candidate` ◆、`is_marked_major` ◆、`make_exception` ⚠ ◆、`mark_object` ⚠ ◆、`mark_object_slot` ⚠ ◆ △、`mark_value` ⚠ ◆ △、`note_old_finalizable`、`note_old_object_freed` ◆ △、`note_weak_slot` ◆ △、`pin_all_cb` ◆ △、`process_weak_slots` ⚠ ◆ △、`propagate` ⚠ ◆ △、`push_gray` ⚠ ◆、`push_root` ⚠ ◆、`raise_keyboard_interrupt` ⚠ ◆、`raise_memory_error` ⚠ ◆、`register_old_finalizable` ◆、`register_old_weak` ◆、`register_remembered` ⚠ ◆、`register_type`、`remove_conservative_range` ⚠、`resurrect_finalizer` ⚠ ◆ △、`resurrect_old_finalizers` ⚠ ◆ △、`revive_in_sweep` ◆、`scan_old_finalizable_candidates` ⚠ ◆ λ、`stats` ⚠ ◆、`take_interrupt` ⚠ ◆、`trace_object` ⚠ ◆ △、`trace_old_children_cb` ⚠ ◆ △、`trace_remembered` ⚠ ◆ △ λ、`trace_roots` ⚠ ◆ △、`try_allocate_old` ⚠ ◆、`try_pin_conservative` ⚠ ◆ △、`type_of` ◆、`verify_barriers` ⚠ ◆ △ λ、`visit_object_cb` ⚠ ◆ △、`visit_old_object_cb` ⚠ ◆ △、`visit_old_value_cb` ⚠ ◆ △、`visit_old_values_cb` ⚠ ◆ △、`visit_value_cb` ⚠ ◆ △、`visit_values_cb` ⚠ ◆ △、`write_barrier` ⚠、`write_barrier_dirty_chunk` ⚠ ◆、`write_barrier_holder` ⚠ ◆、`write_barrier_impl` ⚠ ◆、`write_barrier_value` ⚠ ◆
- `pyl::mm::(匿名命名空间)`：`barrier_verify_object` ◆ △、`barrier_verify_value` ◆ △、`epoch_bits` ◆、`gc_metadata_abort` ◆、`gc_pause_now_ns` ⚠ ◆、`is_black` ◆、`is_gray` ◆、`push_or_abort` ◆、`reserve_or_abort` ◆ △、`young_large_flags_ok` ◆
- `pyl::mm::(匿名命名空间)::ScopedPauseTimer`：`ScopedPauseTimer` ⚠ ◆ △、`stop` ⚠ ◆ △、`~ScopedPauseTimer` ⚠ ◆ △

**`src/mm/gc.h`**

- `pyl::mm::Heap`：`block_usable_bytes` ◆、`can_drain_finalizers` ◆、`current_white` ◆ △、`errors`、`free_block` ⚠ ◆、`free_block_any` ⚠ ◆、`gray_count`、`has_pending_finalizers`、`hooks` ◆ △、`is_valid_object_pointer`、`is_young` ◆、`major_active` ◆、`major_marking` ◆、`minor_used` ◆、`note_allocation` ◆、`old_bytes` ◆、`old_raw_count`、`old_raw_pages`、`owns_block` ⚠ ◆、`peek_interrupt` ⚠、`phase` ◆、`pin_forever`、`remembered_count`、`reset_step_debt` ◆、`retrace_object` ⚠ ◆ △、`roots` ◆、`set_eval_breaker_hint`、`set_hooks`、`set_max_blocks`、`set_minor_threshold` ◆、`step_debt`、`sweep_window_alloc` ◆ △、`take_old_sweep_relinked`、`try_alloc_block` ⚠ ◆、`try_allocate` ⚠ ◆、`try_allocate_nozero` ⚠ ◆、`type_table` ◆ △、`young_used`
- `pyl::mm::HeapConfig`：`HeapConfig`
- `pyl::mm::HeapHooks`：`HeapHooks`
- `pyl::mm::HeapStats`：`HeapStats` ◆
- `pyl::mm::RootScope`：`RootScope` ◆、`get` ◆、`pin` ⚠ ◆、`watermark` ◆、`~RootScope` ◆

**`src/mm/immix.cpp`**

- `pyl::mm::BlockArena`：`block_of` ◆ △、`new_chunk` ◆、`owns` ◆、`reclaim_empty_chunks` ◆ △ λ、`reset` ◆ △、`~BlockArena` ◆ △
- `pyl::mm::ImmixSpace`：`acquire_block` ◆、`acquire_evac_block` ◆ △、`allocate` ⚠ ◆、`allocate_evac` ◆ △、`allocate_in` ◆、`begin_collection` ⚠ ◆ △、`block_clear_alloc_bit` ◆ △、`block_has_alloc_bit`、`block_has_free_line` ⚠ ◆、`block_init` ◆、`block_is_empty` ⚠ ◆ △、`block_reset_free` ◆、`block_set_alloc_bit` ◆、`clear_marks` ◆ △、`destroy` ◆ △、`find_hole` ◆、`finish_collection` ◆ △、`for_each_collect_object` ⚠、`grow` ◆、`init`、`is_evac_address`、`mark_lines` ◆ △、`object_start_for` ◆ △、`pop_free` ◆、`pop_recyclable` ◆、`push_free` ◆、`push_recyclable` ◆、`stats` ◆、`update_block_class` ◆ λ、`~ImmixSpace` ◆ △
- `pyl::mm::(匿名命名空间)`：`align_ptr` ◆、`clz64` ◆ △、`ctz64` ◆ △

**`src/mm/immix.h`**

- `pyl::mm::BlockArena`：`BlockArena`、`chunk_blocks` ◆、`chunk_bytes` ◆
- `pyl::mm::ImmixSpace`：`ImmixSpace`、`allocate_fast` ◆、`allocate_fast_nozero` ◆、`block_of` ◆ △、`capacity_bytes` ◆ △、`chunk_bytes` ◆、`freed_bytes_total` ◆、`note_forwarded` ◆ △、`note_pinned` ◆ △、`owns` ◆、`set_max_blocks`、`used_bytes` ◆
- `pyl::mm::ImmixSpace::Stats`：`Stats` ◆

**`src/mm/interrupt.cpp`**

- `—`：`mm_sigint_handler` ⚠
- `pyl::mm::InterruptSource`：`epoch` ⚠ ◆、`install` ⚠、`peek` ⚠、`request` ⚠、`take` ◆、`uninstall` ⚠

**`src/mm/mm_config.h`**

- `pyl::mm`：`mm_ctz64` ◆ △、`normalize_chunk_bytes` ◆ △

**`src/mm/object.h`**

- `pyl::mm`：`hb_age` ◆ △、`hb_color` ◆、`hb_get_forward` ◆、`hb_is_forwarded` ◆、`hb_is_old` ◆、`hb_set_age` ◆ △、`hb_set_forward` ◆ △
- `pyl::mm::SlotVisitor`：`visit` ⚠ ◆ △、`visit_values` ⚠ ◆ △
- `pyl::mm::TypeDescriptor`：`TypeDescriptor`

**`src/mm/old_space.cpp`**

- `pyl::mm`：`old_raw_link` ◆
- `pyl::mm::OldSpace`：`alloc_block` ⚠ ◆、`alloc_large_page` ⚠ ◆、`alloc_small_page` ⚠ ◆、`allocate` ⚠ ◆、`begin_sweep` ⚠ ◆ △、`can_release_large_object` ⚠ ◆ △、`class_bytes`、`class_for_size` ◆、`contains` ⚠、`erase_page_map` ⚠ ◆、`evict_large_free_one` ⚠ ◆ △、`finish_sweep` ⚠ ◆ △ λ、`for_each_object` ⚠ λ、`free_block` ⚠ ◆、`free_block_any` ⚠ ◆、`free_block_in_page` ⚠ ◆、`free_large_page` ⚠ ◆、`link_free_list` ◆、`link_raw_list` ◆、`map_clear` ◆ △、`map_ensure_room` ⚠ ◆、`map_erase_page` ⚠ ◆、`map_find_for_addr` ⚠ ◆、`map_grow` ⚠ ◆、`map_insert` ⚠ ◆、`mark_large_young` ⚠ ◆、`note_gc_cycle` ⚠ ◆ △、`object_start_for` ⚠ ◆ △、`owns_block` ⚠ ◆、`prepare_conservative_index` ⚠ ◆ △、`push_page` ◆、`raw_page_count`、`release_large_object` ⚠ ◆ △、`remove_page` ◆、`unlink_free_list` ◆、`unlink_raw_list` ◆、`usable_bytes` ◆、`young_large_object_for` ⚠ ◆ △
- `pyl::mm::(匿名命名空间)`：`old_free_link` ◆、`old_map_hash` ◆

**`src/mm/old_space.h`**

- `pyl::mm`：`old_ctz64` ◆ △
- `pyl::mm::OldSpace`：`OldSpace`、`bytes` ◆、`for_each` ⚠ ◆ △、`for_each_with_sweep_flag` ⚠ ◆、`freed_bytes_total` ◆、`init`、`object_count` ◆、`raw_count`、`take_sweep_relinked`

**`src/mm/roots.cpp`**

- `pyl::mm::RootStack`：`destroy` ◆ △、`ensure` ◆、`init`、`push` ◆、`trace` ⚠ ◆ △、`~RootStack` ◆ △

**`src/mm/roots.h`**

- `pyl::mm::RootStack`：`RootStack`、`get` ◆、`size` ◆、`truncate` ◆、`watermark` ◆

**`src/mm/value.h`**

- `pyl::mm`：`align_up` ◆、`i_fits48` ◆、`v_dbl` ◆、`v_dblv` ◆、`v_int` ◆、`v_int48` ◆、`v_is_bool` ◆、`v_is_double` ◆、`v_is_int` ◆、`v_is_none` ◆、`v_is_ptr` ◆、`v_is_tagged` ◆、`v_ptr` ◆、`v_ptrv` ◆、`v_truthy_raw` ◆、`vtag` ◆

**`src/pyl_objects.h`**

- `pyl`：`bytearray_inline_cap`、`ci_foriter_next`、`ci_init_ret`、`ci_mon_id`、`ci_set_foriter_next`、`ci_set_init_ret`、`ci_set_started`、`ci_started`、`dict_ctrl`、`dict_ctrl_set`、`dict_h2`、`dict_index_bytes`、`dict_key_bloom_bit`、`frame_stack_base`、`frame_stack_init`、`gc_is_old`、`inst_cap`、`inst_ext`、`inst_has_ext`、`inst_inline_cap`、`inst_payload`、`inst_set_cap`、`inst_slots_inline`、`list_inline_cap`、`list_observe_val`、`list_set_strat`、`list_strat`、`mon_bit`、`mv_is_released`、`mv_shape`、`mv_strides`、`ni_its`、`pyl_shared_kind_is_sync`、`pyl_str_alloc_size`、`pyl_str_cp_hint`、`pyl_str_cp_slot_get`、`pyl_str_cp_slot_set`、`pyl_str_has_cp_slot`、`str_bytes_are_ascii` ⚠、`type_attr_cache_init`

**`src/pyl_opcode.h`**

- `pyl`：`i_a`、`i_b`、`i_bx`、`i_c`、`i_k`、`i_op`、`i_sbx`、`i_sj`、`mk_iABC`、`mk_iABCk`、`mk_iABx`、`mk_iAsBx`、`mk_iJ`、`mk_misc`

**`src/pyl_roots.h`**

- `—`：`pyl::Handle<pyl::Dict>::Arrow::operator->() const`、`pyl::Handle<pyl::Dict>::operator->() const`、`pyl::Handle<pyl::Set>::Arrow::operator->() const`、`pyl::Handle<pyl::Set>::operator->() const`、`pyl::Root<pyl::Array>::Arrow::operator->() const`、`pyl::Root<pyl::Array>::operator->() const`、`pyl::Root<pyl::Bytes>::Arrow::operator->() const`、`pyl::Root<pyl::Bytes>::operator->() const`、`pyl::Root<pyl::Dict>::Arrow::operator->() const`、`pyl::Root<pyl::Dict>::operator->() const`、`pyl::Root<pyl::DictView>::Arrow::operator->() const`、`pyl::Root<pyl::DictView>::operator->() const`、`pyl::Root<pyl::Function>::Arrow::operator->() const`、`pyl::Root<pyl::Function>::operator->() const`、`pyl::Root<pyl::Instance>::Arrow::operator->() const`、`pyl::Root<pyl::Instance>::operator->() const`、`pyl::Root<pyl::List>::Arrow::operator->() const`、`pyl::Root<pyl::List>::operator->() const`、`pyl::Root<pyl::Module>::Arrow::operator->() const`、`pyl::Root<pyl::Module>::operator->() const`、`pyl::Root<pyl::Native>::Arrow::operator->() const`、`pyl::Root<pyl::Native>::operator->() const`、`pyl::Root<pyl::Set>::Arrow::operator->() const`、`pyl::Root<pyl::Set>::operator->() const`、`pyl::Root<pyl::Slice>::Arrow::operator->() const`、`pyl::Root<pyl::Slice>::operator->() const`、`pyl::Root<pyl::Str>::Arrow::operator->() const`、`pyl::Root<pyl::Str>::operator->() const`、`pyl::Root<pyl::Super>::Arrow::operator->() const`、`pyl::Root<pyl::Super>::operator->() const`
- `pyl`：`addr_root_attach`、`addr_root_detach`、`gc_assert_allowed`、`gc_pin` ⚠、`gc_unpin_at`、`list_push` ⚠、`list_reserve` ⚠、`pyl_addr_root_co`、`pyl_addr_root_depth`、`pyl_addr_root_land`、`pyl_addr_root_land_co`、`stack_raise_top`、`stack_shrink_top`、`v_ptrv`
- `pyl::CallDepthGuard`：`CallDepthGuard` ⚠、`~CallDepthGuard`
- `pyl::Handle<pyl::Array>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Dict>`：`Handle`、`check_co`、`operator bool`、`raw`、`value`
- `pyl::Handle<pyl::Dict> pyl`：`root_arg` ⚠
- `pyl::Handle<pyl::DictView>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Function>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Function> pyl`：`root_arg` ⚠
- `pyl::Handle<pyl::Instance>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::List>`：`Handle`、`check_co`、`operator bool`、`value`
- `pyl::Handle<pyl::List> pyl`：`root_arg` ⚠
- `pyl::Handle<pyl::MemView>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Set>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Slice>`：`Handle`、`check_co`、`value`
- `pyl::Handle<pyl::Slice> pyl`：`root_arg` ⚠
- `pyl::Handle<pyl::Super>`：`Handle`、`check_co`、`value`
- `pyl::IterGuard`：`~IterGuard`
- `pyl::MoveFreeze`：`MoveFreeze`、`~MoveFreeze`
- `pyl::NoGCGuard`：`NoGCGuard`
- `pyl::ReentryGuard`：`ReentryGuard` ⚠、`~ReentryGuard`
- `pyl::Root<pyl::Array>`：`Root` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<pyl::Array> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::BigInt>`：`Root` ⚠、`~Root`
- `pyl::Root<pyl::ByteArray>`：`Root` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<pyl::Bytes>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::DecCtx>`：`Root` ⚠、`~Root`
- `pyl::Root<pyl::Dict>`：`Root` ⚠、`handle` ⚠、`operator bool`、`raw`、`set` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Dict> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::DictView>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::DictView> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Function>`：`Root` ⚠、`handle` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Function> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Instance>`：`Root` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<pyl::Instance> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::List>`：`Root` ⚠、`handle` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<pyl::List> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::MemView>`：`Root` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<pyl::MemView> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Module>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Native>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::PluginObj>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Regex>`：`Root` ⚠、`~Root`
- `pyl::Root<pyl::Set>`：`Root` ⚠、`set` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Set> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Slice>`：`Root` ⚠、`handle` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Slice> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Str>`：`Root` ⚠、`raw`、`rebind` ⚠、`set` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Super>`：`Root` ⚠、`value`、`~Root`
- `pyl::Root<pyl::Super> pyl`：`root_arg` ⚠
- `pyl::Root<pyl::Tuple>`：`Root` ⚠、`raw`、`value`、`~Root`
- `pyl::Root<unsigned long>`：`Root`、`check_co`、`dismiss`、`get`、`rebind` ⚠、`set` ⚠、`~Root`
- `pyl::RootScope`：`RootScope`、`get`、`keep_nonmoving` ⚠、`pin` ⚠、`set`、`slot` ⚠、`~RootScope`
- `pyl::SbGuard`：`SbGuard`、`~SbGuard` ⚠

**`src/pyl_runtime_api.h`**

- `pyl`：`list_push` ⚠、`plugin_allows_attrs`、`pyl_gc_pause_exit_check`、`pyl_hexval`、`pyl_new_bytes` ⚠、`pyl_utf8_decode_tolerant`、`pyl_utf8_enc`、`v_bl_data`、`v_bl_len`、`v_is_bigint`、`v_is_byteslike`、`v_is_decctx`、`v_is_decimal`、`v_is_memview`
- `pyl::RawBufOwner`：`RawBufOwner`、`~RawBufOwner` ⚠

**`src/pyl_vm.h`**

- `pyl`：`bytes_hash_lazy` ⚠、`gc_alloc` ⚠、`gc_alloc_nozero` ⚠、`gc_barrier` ⚠、`gc_barrier_chunk` ⚠、`gc_barrier_holder` ⚠、`gc_baseline_due`、`gc_block_usable_size`、`gc_due` ⚠、`gc_fill_barrier_needed`、`gc_is_young_object`、`gc_payload_add`、`gc_payload_sub`、`ic_slot_live`、`ic_sync_check_stamps`、`pyl_bytes_equal` ⚠、`pyl_bytes_prefix_equal` ⚠、`pyl_rstr` ⚠、`pyl_str_c` ⚠、`str_eq` ⚠、`str_hash` ⚠、`str_hash_lazy` ⚠、`v_is_notimpl`
- `pyl::StrBuf`：`init`

**`src/runtime/array_mod.cpp`**

- `pyl`：`arr_concat` ⚠、`arr_encode_elem` ⚠、`arr_get_elem` ⚠、`arr_itemsize`、`arr_load_i64`、`arr_repeat` ⚠、`arr_reserve` ⚠、`arr_set_elem` ⚠、`arr_slice` ⚠、`arr_typecode_char`、`pyl_new_array` ⚠、`rt_register_array_core` ⚠
- `pyl::(匿名命名空间)`：`arr_reserve_add` ⚠、`m_arr_append<…>` ⚠ λ、`m_arr_buffer_info` ⚠、`m_arr_frombytes<…>` ⚠ λ、`m_arr_insert<…>` ⚠ λ、`m_arr_pop<…>` ⚠ λ、`m_arr_reverse`、`m_arr_tobytes` ⚠、`m_arr_tolist` ⚠

**`src/runtime/binascii_mod.cpp`**

- `pyl`：`rt_register_binascii` ⚠
- `pyl::(匿名命名空间)`：`b_arg_bytes` ⚠、`b_mod_fn` ⚠、`bn_a2b_qp` ⚠、`bn_b2a_qp` ⚠、`bn_hexlify` ⚠、`bn_unhexlify` ⚠、`hexval`

**`src/runtime/blocking_mod.cpp`**

- `pyl`：`bl_poll` ⚠、`bl_set_pump` ⚠、`bl_take_ready` ⚠、`block_delay_fn`、`blocking_job_done` ⚠、`blocking_job_run`、`blocking_state` ⚠、`pyl_blocking_destroy` ⚠、`pyl_blocking_poll` ⚠、`pyl_blocking_set_queue_limit` ⚠、`pyl_reg_blocking_native` ⚠、`rt_register_blocking` ⚠
- `pyl::BlockingEntry`：`BlockingEntry`
- `pyl::BlockingJob`：`BlockingJob`
- `pyl::BlockingState`：`BlockingState` ⚠、`~BlockingState` ⚠
- `pyl::(匿名命名空间)`：`sync_job_done` ⚠、`sync_job_run` ⚠、`sync_req_release` ⚠
- `pyl::(匿名命名空间)::SyncBlockReq`：`SyncBlockReq` ⚠、`~SyncBlockReq` ⚠

**`src/runtime/cachestore_mod.cpp`**

- `pyl`：`rt_register_cachestore_core` ⚠
- `pyl::(匿名命名空间)`：`cs_as_node`、`cs_as_store` ⚠、`cs_check_idle` ⚠、`cs_clear` ⚠、`cs_clear_entries` ⚠、`cs_evict_all` ⚠、`cs_expire_of` ⚠、`cs_inc` ⚠、`cs_info` ⚠、`cs_int_field` ⚠、`cs_is_magic`、`cs_is_node_val`、`cs_link_tail` ⚠、`cs_miss` ⚠、`cs_mod_fn` ⚠、`cs_new` ⚠、`cs_no_kw` ⚠、`cs_node_in_store`、`cs_node_linked`、`cs_now` ⚠、`cs_num_val` ⚠、`cs_purge_expired` ⚠、`cs_set` ⚠、`cs_touch` ⚠、`cs_ttl_of` ⚠、`cs_unlink` ⚠
- `pyl::(匿名命名空间)::CsBusyGuard`：`CsBusyGuard` ⚠、`~CsBusyGuard` ⚠

**`src/runtime/collections_native.cpp`**

- `pyl`：`dd_of` ⚠、`dd_source_dict`、`deque_at`、`deque_drop_back`、`deque_drop_front`、`deque_of` ⚠、`deque_push_back` ⚠、`deque_push_front` ⚠、`deque_reserve` ⚠、`deque_reverse_inplace`、`deque_reverse_range`、`deque_self` ⚠、`m_dd_clear` ⚠、`m_dd_items` ⚠、`m_dd_keys` ⚠、`m_dd_values` ⚠、`m_deque_append` ⚠、`m_deque_appendleft` ⚠、`m_deque_clear` ⚠、`m_deque_copy` ⚠、`m_deque_insert` ⚠、`m_deque_pop` ⚠、`m_deque_popleft` ⚠、`m_deque_reverse` ⚠、`m_deque_rotate` ⚠、`n_collections_most_common<…>` ⚠ λ、`new_defaultdict_raw` ⚠、`pyl_defaultdict_set_factory` ⚠、`pyl_deque_delitem` ⚠、`pyl_deque_getitem` ⚠、`pyl_deque_setitem` ⚠、`pyl_new_defaultdict` ⚠、`rt_register_collections_native` ⚠

**`src/runtime/datetime_core.cpp`**

- `pyl`：`check_date_v` ⚠、`check_time_v` ⚠、`days_in_month`、`dt_add_td` ⚠、`dt_wall_us`、`floor_div128`、`i128_to_value` ⚠、`install_classmethod` ⚠、`iso_offset_str` ⚠、`kw_check_unknown` ⚠、`kw_get` ⚠、`leap_year`、`m_td_total_seconds` ⚠、`mk_datetime` ⚠、`mk_timedelta` ⚠、`n_bind_datetime` ⚠、`n_mk_datetime` ⚠、`n_new_timedelta_us` ⚠、`n_set_attr` ⚠、`parse_int_arg` ⚠、`parse_td_arg` ⚠、`pyl_datetime_from_fields` ⚠、`pyl_datetime_new` ⚠、`pyl_datetime_truthy`、`pyl_dt_getattr` ⚠、`pyl_dt_mk_t` ⚠、`pyl_timedelta_abs` ⚠、`pyl_timedelta_from_us` ⚠、`pyl_timedelta_neg` ⚠、`pyl_timedelta_new` ⚠、`pyl_timedelta_repr` ⚠、`pyl_timedelta_str` ⚠、`round_half_even_double` ⚠、`rt_register_datetime_kernel` ⚠、`rt_register_datetime_native` ⚠、`str_lit`、`td_mul_value` ⚠、`tz_is_valid`、`tz_offset_value` ⚠、`value_to_i128`
- `pyl::(匿名命名空间)`：`arg_i64`、`civil_from_days`、`days_from_civil`、`floor_div`、`is_digit`、`mk7` ⚠、`n_add_wall` ⚠、`n_diff_us` ⚠、`n_fmt_iso` ⚠、`n_parse_iso19` ⚠、`n_total_us` ⚠、`two_digit`

**`src/runtime/decimal_mod.cpp`**

- `pyl`：`dec_ctx_getattr` ⚠、`dec_ctx_set_scalar` ⚠、`dec_ctx_setattr` ⚠、`rt_register_decimal_core` ⚠
- `pyl::MpdRawHold`：`~MpdRawHold`
- `pyl::(匿名命名空间)`：`bigconst` ⚠、`cm_Etiny` ⚠、`cm_Etop` ⚠、`cm_clear_flags`、`cm_clear_traps`、`cm_enter` ⚠、`cm_exit`、`cm_self`、`dec_round_from_value`、`dec_round_name`、`dm_adjusted` ⚠、`dm_arg`、`dm_as_integer_ratio<…>` ⚠ λ、`dm_as_tuple` ⚠、`dm_is_canonical`、`dm_is_finite`、`dm_is_infinite`、`dm_is_integer`、`dm_is_nan`、`dm_is_qnan`、`dm_is_signed`、`dm_is_snan`、`dm_is_zero`、`dm_method` ⚠、`dm_mod_fn` ⚠、`dm_operand` ⚠、`dm_radix` ⚠、`dm_self`、`mf_eng` ⚠、`mf_sci` ⚠、`mf_set_format_hook` ⚠、`mf_setcontext` ⚠、`opt_rounding` ⚠

**`src/runtime/diag.cpp`**

- `pyl`：`pyl_install_crash_dump`

**`src/runtime/executor_mod.cpp`**

- `pyl`：`pyl_fiber_executor_destroy` ⚠、`rt_register_fiber_executor` ⚠
- `pyl::CompletedEnt`：`CompletedEnt`、`operator=`、`~CompletedEnt` △
- `pyl::ExecutorCore`：`ExecutorCore` ⚠、`~ExecutorCore` ⚠ △
- `pyl::ExecutorCore::QueueDeleter`：`operator()` ⚠ △
- `pyl::ExecutorCore::WakeReleaser`：`operator()` △
- `pyl::(匿名命名空间)`：`arg_u64`、`ex_complete` ⚠、`ex_create` ⚠、`ex_find` ⚠、`ex_make_result_tuple` ⚠、`ex_next_job` ⚠、`ex_reg` ⚠、`ex_release` ⚠、`ex_set_pump` ⚠、`ex_shutdown` ⚠、`ex_stop_and_join` ⚠ △、`ex_submit` ⚠、`ex_take_one` ⚠、`ex_wait_result` ⚠、`ex_wake_origin` ⚠
- `pyl::(匿名命名空间)::ExRegistry`：`ExRegistry`
- `pyl::(匿名命名空间)::FiberExecRuntime`：`FiberExecRuntime`、`~FiberExecRuntime` ⚠
- `pyl::(匿名命名空间)::WorkerStart`：`WorkerStart`、`~WorkerStart`

**`src/runtime/fiber_core.cpp`**

- `pyl`：`enclosing_stackful_caller`、`ensure_event_registered` ⚠、`ensure_fiber_locals` ⚠、`fiber_check_not_nested` ⚠、`nf_alive` ⚠、`nf_current`、`nf_defer` ⚠、`nf_enable_preempt` ⚠、`nf_fiber` ⚠、`nf_local_clear`、`nf_stackless` ⚠、`nf_vm_state` ⚠、`rt_register_fiber` ⚠

**`src/runtime/fiber_event_mod.cpp`**

- `pyl`：`arg_u64`、`event_deliver_one` ⚠、`event_priority`、`event_wake_waiting` ⚠、`fiber_limit_field`、`nf_event_dispatch` ⚠、`nf_event_handle` ⚠、`nf_event_pending` ⚠、`nf_event_post` ⚠、`nf_event_wait_token` ⚠、`nf_limits_all` ⚠、`nf_mailbox_pop` ⚠、`nf_pending_flags` ⚠、`nf_set_limit` ⚠、`pyl_event_destroy` ⚠、`pyl_event_dispatch` ⚠ λ、`pyl_event_has_pending` ⚠、`pyl_event_post_raw` ⚠、`pyl_event_queue_handle` ⚠、`pyl_event_queue_post` ⚠、`pyl_event_queue_shared` ⚠、`pyl_event_register` ⚠、`pyl_event_unregister` △

**`src/runtime/fiber_internal.h`**

- `pyl::GreenRt`：`GreenRt` ⚠、`~GreenRt`
- `pyl::GreenTimer`：`GreenTimer`
- `pyl::GreenTraceEntry`：`GreenTraceEntry`
- `pyl::GreenWait`：`GreenWait`、`operator=`、`~GreenWait`
- `pyl::GreenWaitQueue`：`GreenWaitQueue` ⚠、`operator=`、`~GreenWaitQueue`
- `pyl::VMEventDispatcher`：`VMEventDispatcher` ⚠、`~VMEventDispatcher` ⚠
- `pyl::VMEventDispatcher::Entry`：`Entry`

**`src/runtime/fiber_sched.cpp`**

- `pyl`：`as_coro_arg` ⚠、`fiber_check_can_suspend` ⚠、`green_context_capture` ⚠、`green_context_module` ⚠、`green_context_set_current` ⚠、`green_done`、`green_drop_wait` ⚠、`green_drop_wait_by_token` ⚠、`green_fiber_module` ⚠、`green_has_active_external_wait`、`green_has_io_wait`、`green_has_non_external_wait`、`green_io_event_cb` ⚠、`green_new_value_tuple` ⚠、`green_now_ns` ⚠、`green_plugin_wait_precheck`、`green_rt` ⚠、`green_secs_to_ns`、`green_timer_clear_root` ⚠、`green_timer_erase` ⚠、`green_timer_roots` ⚠、`green_trace` ⚠、`green_wait_graph_text<…>` ⚠ λ、`green_wake_waiter` ⚠、`green_wq_sweep_idle`、`green_wq_wake_impl` ⚠、`nf_fiber_frames` ⚠、`nf_sched_add` ⚠、`nf_sched_cancel` ⚠、`nf_sched_config` ⚠、`nf_sched_deadlock_info` ⚠、`nf_sched_fiber_info` ⚠、`nf_sched_metrics` ⚠、`nf_sched_set_aging` ⚠、`nf_sched_set_budget` ⚠、`nf_sched_set_deadline` ⚠、`nf_sched_set_priority` ⚠、`nf_sched_state` ⚠、`nf_sched_stats` ⚠、`nf_sched_timer_add` ⚠、`nf_sched_timer_cancel` ⚠、`nf_sched_trace` ⚠、`nf_sched_trace_clear` ⚠、`nf_sched_wait_graph` ⚠、`nf_sched_wait_info` ⚠、`nf_wq_count` ⚠、`nf_wq_new` ⚠、`nf_wq_set_active` ⚠、`nf_wq_waiting` ⚠、`nf_wq_wake` ⚠、`nf_wq_wake_all` ⚠、`pyl_green_cancel_fiber` ⚠、`rt_fiber_green_destroy`、`rt_fiber_green_mark_roots` ⚠ △ λ
- `pyl::IoPollCtx`：`IoPollCtx`、`~IoPollCtx`
- `pyl::IoPollEvent`：`IoPollEvent`

**`src/runtime/functools_native.cpp`**

- `pyl`：`n_cmpkey_make` ⚠、`pyl_cmp_to_key_native` ⚠、`rt_register_functools_native`

**`src/runtime/handles.cpp`**

- `pyl`：`abi_frame_mark`、`abi_frame_release`、`abi_handle_get` ⚠、`abi_handle_perm` ⚠、`abi_handle_release`、`abi_handle_retain` ⚠、`abi_handle_retain_slot` ⚠、`abi_handle_same` ⚠、`abi_handle_temp` ⚠、`abi_handles_destroy` ◇
- `pyl::(匿名命名空间)`：`grow_perm` ⚠ ◇、`grow_temp` ⚠ ◇、`h_oom` ⚠、`handle_gen`、`handle_idx`、`handle_perm`、`is_handle`、`make_handle`、`next_gen`

**`src/runtime/import.cpp`**

- `pyl`：`dots_to_rel` ⚠、`ensure_package` ⚠、`frame_module` ⚠、`is_plz_root` ⚠、`module_locatable` ⚠、`path_is_absolute`、`path_is_sep`、`path_norm`、`plc_cache_enabled` λ、`plc_cache_from` ⚠、`plc_dir_remembered_bad` ⚠、`plc_neighbor_of` ⚠、`plc_remember_bad` ⚠、`pyl_abs_path`、`pyl_add_path` ⚠、`pyl_read_file` ⚠、`pyl_resolve_import` ⚠ λ、`pyl_set_script_dir` ⚠、`pyl_str_abs_path` ⚠、`read_file` ⚠、`rt_register_import` ⚠、`validate_import_name` ⚠

**`src/runtime/io_native.cpp`**

- `pyl`：`pyl_bytesio_new` ⚠、`pyl_io_getattr`、`pyl_io_next_line` ⚠、`pyl_stringio_new` ⚠、`rt_register_io_native` ⚠
- `pyl::(匿名命名空间)`：`bio_readline_value` ⚠、`bio_reserve` ⚠、`bio_self` ⚠、`bio_write_bytes` ⚠、`io_bytes_arg` ⚠、`io_check_open` ⚠、`io_cps_from_str` ⚠、`io_parse_size` ⚠、`io_str_arg` ⚠、`io_str_from_cps` ⚠、`io_str_lit`、`kw_get_io` ⚠、`m_bio_close` ⚠、`m_bio_enter` ⚠、`m_bio_exit` ⚠、`m_bio_fileno` ⚠、`m_bio_flush` ⚠、`m_bio_getvalue` ⚠、`m_bio_iter` ⚠、`m_bio_next` ⚠、`m_bio_read` ⚠、`m_bio_readable` ⚠、`m_bio_readline` ⚠、`m_bio_readlines` ⚠、`m_bio_seek` ⚠、`m_bio_seekable` ⚠、`m_bio_tell` ⚠、`m_bio_truncate` ⚠、`m_bio_writable` ⚠、`m_bio_write` ⚠、`m_sio_close` ⚠、`m_sio_enter` ⚠、`m_sio_exit` ⚠、`m_sio_fileno` ⚠、`m_sio_flush` ⚠、`m_sio_getvalue` ⚠、`m_sio_iter` ⚠、`m_sio_next` ⚠、`m_sio_read` ⚠、`m_sio_readable` ⚠、`m_sio_readline` ⚠、`m_sio_readlines` ⚠、`m_sio_seek` ⚠、`m_sio_seekable` ⚠、`m_sio_tell` ⚠、`m_sio_truncate` ⚠、`m_sio_writable` ⚠、`m_sio_write` ⚠、`sio_readline_value` ⚠、`sio_reserve` ⚠、`sio_self` ⚠、`sio_write_ascii` ⚠、`sio_write_cps` ⚠

**`src/runtime/itertools_mod.cpp`**

- `pyl`：`rt_register_itertools_kernels` ⚠
- `pyl::(匿名命名空间)`：`as_int_arg` ⚠、`kw_get` ⚠、`make_natiter` ⚠、`n_chain_new` ⚠、`n_count` ⚠、`n_repeat` ⚠、`set_extra` ⚠、`tuple_from_pool` ⚠、`tuple_from_pool_raw` ⚠、`tuple_from_pools` ⚠、`tuple_from_pools_raw` ⚠

**`src/runtime/loadlib_api_core.cpp`**

- `pyl`：`abi_oom_pending` ⚠、`abi_slot_error` ⚠、`api_ret` ⚠、`ext_lookup_exc` ⚠、`new_object_init` ⚠、`take_test_newobj_failure`、`x_aio_post`、`x_aio_running`、`x_aio_unwatch` ⚠、`x_aio_wake`、`x_aio_wake_ref`、`x_aio_wake_unref`、`x_aio_warm` ⚠、`x_aio_watch` ⚠、`x_aio_watch_cb` ⚠、`x_arg` ⚠、`x_as_float` ⚠、`x_as_int` ⚠、`x_as_int_u64` ⚠、`x_barrier` ⚠、`x_byte_len` ⚠、`x_bytes_copy` ⚠、`x_bytes_data` ⚠、`x_handle_release`、`x_handle_retain` ⚠、`x_handle_retain_slot` ⚠、`x_handle_same` ⚠、`x_list_push` ⚠、`x_nargs`、`x_new_bytes` ⚠、`x_new_dict` ⚠、`x_new_float`、`x_new_function` ⚠、`x_new_int` ⚠、`x_new_int_u64` ⚠、`x_new_list` ⚠、`x_new_module` ⚠、`x_new_object` ⚠、`x_new_str` ⚠、`x_new_tuple` ⚠、`x_pending`、`x_plugin_self` ⚠、`x_raise` ⚠、`x_raise_value` ⚠、`x_self_value` ⚠、`x_str_copy` ⚠、`x_str_data` ⚠、`x_type_name` ⚠、`x_typeof` ⚠、`x_vm_state_get`

**`src/runtime/loadlib_api_v13.cpp`**

- `pyl`：`x_clear_pending`、`x_dict_next` ⚠、`x_get_pending` ⚠、`x_green_cancelled`、`x_green_yield` ⚠、`x_list_set` ⚠、`x_new_bytearray` ⚠、`x_new_bytes_uninit` ⚠、`x_new_list_n` ⚠、`x_seq_get` ⚠、`x_shared_data` ⚠、`x_temp_mark`、`x_temp_release`

**`src/runtime/loadlib_internal.h`**

- `pyl`：`as_vm`、`hret` ⚠、`hval` ⚠
- `pyl::AbiSlotGuard`：`AbiSlotGuard`
- `pyl::ExtSelfGuard`：`ExtSelfGuard`、`~ExtSelfGuard`

**`src/runtime/loadlib_trampoline.cpp`**

- `pyl`：`extfn_free`、`make_ext_native` ⚠、`native_register_module` ⚠、`pyl_ext_make_ctx_method` ⚠、`pyl_ext_wrap_entry` ⚠、`pyl_test_new_object_fail_next`、`rt_register_loadlib` ⚠
- `pyl::(匿名命名空间)::HookFrame`：`HookFrame` ⚠、`finish`、`~HookFrame`

**`src/runtime/lru_mod.cpp`**

- `pyl`：`m_lru_cache_clear` ⚠、`m_lru_cache_info` ⚠、`rt_register_lru` ⚠
- `pyl::LruBusy`：`LruBusy`、`~LruBusy`
- `pyl::LruSlotRollback`：`~LruSlotRollback`
- `pyl::(匿名命名空间)`：`lru_link_tail`、`lru_make_key<…>` ⚠ λ、`lru_slots_grow` ⚠、`lru_unlink`

**`src/runtime/methods_bytes.cpp`**

- `pyl`：`bl_find_impl` ⚠、`bl_needle` ⚠、`bl_prefix_match`、`bl_ret` ⚠、`bl_startswith_impl` ⚠、`codec_args<…>` ⚠ λ、`fromhex_arg` ⚠、`m_bl_count` ⚠、`m_bl_decode` ⚠、`m_bl_endswith` ⚠、`m_bl_find` ⚠、`m_bl_hex` ⚠、`m_bl_index` ⚠、`m_bl_isascii` ⚠、`m_bl_ljust` ⚠、`m_bl_lower` ⚠、`m_bl_lstrip` ⚠、`m_bl_replace<…>` ⚠ λ、`m_bl_rfind` ⚠、`m_bl_rindex` ⚠、`m_bl_rstrip` ⚠、`m_bl_split<…>` ⚠ λ、`m_bl_startswith` ⚠、`m_bl_strip` ⚠、`m_bl_translate` ⚠、`m_bl_upper` ⚠、`m_bytearray_fromhex` ⚠、`m_bytes_fromhex` ⚠、`m_str_encode` ⚠、`methods_reg_bytes_io` ⚠、`parse_hex_into` ⚠
- `pyl::HexValTable`：`HexValTable`

**`src/runtime/methods_file.cpp`**

- `pyl`：`as_file` ⚠、`file_check_open` ⚠、`file_check_readable` ⚠、`file_is_readable`、`file_rbuf_sync`、`file_seek64`、`file_tell64`、`file_write_checked` ⚠、`m_file_close` ⚠、`m_file_enter` ⚠、`m_file_exit` ⚠、`m_file_fileno` ⚠、`m_file_flush` ⚠、`m_file_isatty` ⚠、`m_file_read` ⚠、`m_file_readable` ⚠、`m_file_readline` ⚠、`m_file_readlines` ⚠、`m_file_seek` ⚠、`m_file_seekable` ⚠、`m_file_tell` ⚠、`m_file_truncate` ⚠、`m_file_writable` ⚠

**`src/runtime/methods_internal.h`**

- `pyl`：`methods_as_dict` ⚠、`methods_as_list` ⚠、`methods_as_str` ⚠

**`src/runtime/methods_map_set.cpp`**

- `pyl`：`as_set` ⚠、`m_dict_clear` ⚠、`m_dict_items` ⚠、`m_dict_keys` ⚠、`m_dict_popitem` ⚠、`m_dict_values` ⚠、`m_set_clear` ⚠、`m_set_pop` ⚠、`methods_reg_map_set` ⚠、`mp_self_dict` ⚠、`set_check_mutable` ⚠

**`src/runtime/methods_memview.cpp`**

- `pyl`：`m_mv_cast` ⚠、`m_mv_enter` ⚠、`m_mv_exit`、`m_mv_hex` ⚠、`m_mv_release`、`m_mv_tobytes<…>` ⚠ λ、`m_mv_tolist` ⚠、`m_mv_toreadonly` ⚠、`mv_to_bytes_flat` ⚠、`mv_tolist_rec` ⚠

**`src/runtime/methods_misc.cpp`**

- `pyl`：`int64_to_bytes_impl` ⚠、`int_byteorder_little` ⚠、`m_ba_append` ⚠、`m_int_bit_length` ⚠、`m_int_to_bytes<…>` ⚠ λ、`m_slice_indices` ⚠、`m_str_byte_len` ⚠、`m_str_enable_side_table` ⚠、`payload_owner`、`payload_peer`、`payload_self` ⚠、`pyl_reg_native` ⚠、`reg_method` ⚠、`reg_static_native` ⚠、`rt_register_methods` ⚠、`rt_register_payload_types` ⚠、`str_maketrans_key_cp` ⚠

**`src/runtime/methods_seq.cpp`**

- `pyl`：`agen_is_exc_class`、`agen_is_exc_inst`、`as_asyncgen` ⚠、`exc_is_genexit` ⚠、`list_make_room` ⚠、`m_agen_aiter` ⚠、`m_list_append` ⚠、`m_list_clear` ⚠、`m_list_copy` ⚠、`m_list_insert` ⚠、`m_list_pop` ⚠、`m_list_reverse` ⚠、`m_list_sort_fast_plain` ⚠ λ、`methods_reg_seq` ⚠、`pyl_exc_is_genexit` ⚠、`pyl_gen_close_fn`、`pyl_gen_send_fn`、`pyl_gen_throw_fn`、`sort_ent_cmp`、`sort_fill_ent`、`sort_homog_kind`、`sort_int_of`、`sort_str_cmp`、`sort_val_cmp`

**`src/runtime/methods_str.cpp`**

- `pyl`：`arg_maxsplit` ⚠、`case_map`、`case_put` ⚠、`case_put_lower_ctx` ⚠、`find_window` ⚠、`find_window_args` ⚠、`has_cased_after`、`just_impl` ⚠ λ、`m_str_capitalize` ⚠、`m_str_center` ⚠、`m_str_count` ⚠、`m_str_endswith` ⚠、`m_str_expandtabs` ⚠、`m_str_find` ⚠、`m_str_index` ⚠、`m_str_insert_boundaries` ⚠、`m_str_isXX` ⚠、`m_str_isalnum` ⚠、`m_str_isalpha` ⚠、`m_str_isascii` ⚠、`m_str_isdigit` ⚠、`m_str_isidentifier` ⚠、`m_str_islower` ⚠、`m_str_isspace` ⚠、`m_str_istitle` ⚠、`m_str_isupper` ⚠、`m_str_ljust` ⚠、`m_str_lower` ⚠、`m_str_lstrip` ⚠、`m_str_partition` ⚠、`m_str_removeprefix` ⚠、`m_str_removesuffix` ⚠、`m_str_replace<…>` ⚠ λ、`m_str_rfind` ⚠、`m_str_rindex` ⚠、`m_str_rjust` ⚠、`m_str_rpartition` ⚠、`m_str_rsplit<…>` ⚠ λ、`m_str_rstrip` ⚠、`m_str_split<…>` ⚠ λ、`m_str_startswith` ⚠、`m_str_strip` ⚠、`m_str_swapcase` ⚠、`m_str_title` ⚠、`m_str_upper` ⚠、`m_str_zfill` ⚠、`methods_reg_str` ⚠、`rsplit_by_sep` ⚠、`rsplit_ws` ⚠ λ、`sf_utf8_step`、`split_by_sep` ⚠ λ、`split_reserve_hint`、`split_ws` ⚠ λ、`splitline_is_boundary`、`splitlines_next_candidate`、`str_find_impl` ⚠、`str_insert_boundaries` ⚠、`str_is_space_cp`、`str_kw_get` ⚠、`str_kw_reject_other` ⚠、`str_map_case` ⚠、`str_map_case_ascii` ⚠、`str_map_case_generic` ⚠、`str_maxsplit_val` ⚠、`str_no_kw` ⚠、`str_noargs` ⚠、`str_partition_impl` ⚠、`str_prefix_match_w`、`strip_impl` ⚠ λ、`uc_dec`、`utf8_prev_start`、`ws_scan_token`、`ws_scan_token_backward`、`ws_skip_backward`、`ws_skip_forward`
- `pyl::AsciiCaseTables`：`AsciiCaseTables`

**`src/runtime/monitoring.cpp`**

- `pyl`：`arg_int` ⚠、`as_frame`、`check_tool` ⚠、`code_proto`、`ev_local`、`ev_name`、`for_each_proto_gc<…>` λ、`frame_globals`、`frame_init` ⚠、`frame_locals` ⚠、`frame_still_live`、`frame_sync`、`frame_sync_raw`、`mo_clear_tool` ⚠、`mo_free_tool` ⚠、`mo_get_events` ⚠、`mo_get_local_events` ⚠、`mo_get_tool` ⚠、`mo_get_tool_name` ⚠、`mo_register_callback` ⚠、`mo_restart_events<…>` λ、`mo_set_events` ⚠、`mo_set_local_events` ⚠、`mo_use_tool` ⚠、`mon_c_events_active`、`mon_clear_tool_local` λ、`mon_co_alive`、`mon_destroy`、`mon_fn` ⚠、`mon_frame_repr` ⚠、`mon_norm_event_set` ⚠、`mon_proto_free` ⚠ △、`mon_recompute_active` λ、`mon_state` ⚠、`mon_used` ⚠、`new_singleton` ⚠、`pm_bytes`、`pm_disable` ⚠、`pm_disabled`、`pm_of` ⚠、`ptr_key` ⚠、`rt_register_monitoring` ⚠、`str_is`、`sy_getprofile` ⚠、`sy_gettrace` ⚠、`sy_setprofile` ⚠、`sy_settrace` ⚠、`tool_enabled` ⚠
- `pyl::MonErrRestoreGuard`：`MonErrRestoreGuard`、`~MonErrRestoreGuard`
- `pyl::MonUnwindGuard`：`MonUnwindGuard`

**`src/runtime/perf_heap_bisect.cpp`**

- `pyl`：`arg_index` ⚠、`heap_require` ⚠、`heap_set` ⚠、`kw_get` ⚠、`n_heapq_nlargest_fast` ⚠、`n_heapq_nsmallest_fast` ⚠、`n_heapq_topn<…>` ⚠ λ、`parse_bisect_args` ⚠、`scalar_cmp2`

**`src/runtime/prelude.cpp`**

- `pyl`：`probe_stdlib_file<…>` ⚠ λ、`pyl_embedded_std`、`resolve_std_proto` ⚠、`rt_run_script_modules`、`stdlib_is_plz` ⚠、`stdlib_roots` ⚠、`trusted_stdlib_root` ⚠
- `pyl::CachedStdPlc`：`CachedStdPlc`、`operator=`、`~CachedStdPlc`

**`src/runtime/regex_compile.cpp`**

- `pyl`：`all_literal`、`collect_prefix` ⚠、`first_set_walk` ⚠、`node_fixed_len` ⚠、`node_max_len` ⚠、`node_min_len` ⚠、`prescan_inline_flags` ⚠、`re_compute_info` ⚠、`re_free_prog` △
- `pyl::REmitter`：`REmitter`、`emit` ⚠、`emit_rep_star` ⚠、`group_body_atom` ⚠、`is_single_atom`、`node` ⚠、`node_may_be_empty` ⚠、`~REmitter`
- `pyl::RParser`：`RParser` ⚠、`alt` ⚠、`eat`、`fail` ⚠、`fold_char_node` ⚠、`group_body` ⚠、`hexval`、`look_body` ⚠、`make_char_node` ⚠、`named_backref` ⚠、`named_group` ⚠、`node_consumes` ⚠、`parse` ⚠、`parse_atom` ⚠、`parse_atom_impl` ⚠、`parse_class` ⚠、`parse_class_unicode` ⚠ λ、`parse_counts` ⚠、`parse_escape<…>` ⚠ λ、`peekc`、`posix_bitmap<…>` ⚠ λ、`repeat` ⚠、`seq` ⚠、`~RParser`

**`src/runtime/regex_exec.cpp`**

- `pyl`：`make_match` ⚠、`match_group_index` ⚠、`match_group_val` ⚠、`re_class_match_at` ⚠、`re_do_match` ⚠、`re_search_from` ⚠、`rex_char_adv`、`rex_exec` ⚠、`rex_look` ⚠、`rex_rep_bytes` ⚠、`rex_rep_str` ⚠、`rex_word`、`subj_check_mix` ⚠、`subj_empty` ⚠、`subj_slice` ⚠、`subj_view` ⚠
- `pyl::LookSnap`：`LookSnap` ⚠、`~LookSnap`
- `pyl::RexCtx`：`RexCtx`

**`src/runtime/regex_internal.h`**

- `pyl`：`bm_add` ⚠、`bm_fill` ⚠、`bm_from_cp_ranges` ⚠、`bm_has` ⚠、`cp_ranges_complement` ⚠、`cp_ranges_has` ⚠、`cp_ranges_normalize` ⚠、`re_iter_all（重载 (pyl::VM&, pyl::Regex*, pyl::SubjV const&, pyl::rn_findall(p）` ⚠
- `pyl::RNode`：`RNode`、`operator=`、`~RNode`
- `pyl::RegexProg`：`RegexProg`、`~RegexProg` △

**`src/runtime/regex_mod.cpp`**

- `pyl`：`as_match` ⚠、`as_regex` ⚠、`match_span_unit` ⚠、`mm_end` ⚠、`mm_group` ⚠、`mm_groupdict` ⚠、`mm_groups` ⚠、`mm_span` ⚠、`mm_start` ⚠、`need_args` ⚠、`opt_flags` ⚠、`opt_group_idx` ⚠、`opt_int` ⚠、`re_bounds<…>` ⚠ λ、`re_bounds_units` ⚠、`re_method` ⚠、`re_mod_fn` ⚠、`rm_fullmatch` ⚠、`rm_groupindex` ⚠、`rm_match` ⚠、`rm_pattern` ⚠、`rm_search` ⚠、`rn_escape` ⚠

**`src/runtime/rt_async.cpp`**

- `pyl`：`aio_accept` ⚠、`aio_close` ⚠、`aio_listen` ⚠、`aio_pending` ⚠、`aio_port` ⚠、`aio_recv` ⚠、`aio_send` ⚠、`aio_socket` ⚠、`aio_unwatch_bi` ⚠、`aio_watch_bi` ⚠、`n_co_alive` ⚠、`n_html_unescape_ascii` ⚠、`n_ipv4_format_int` ⚠、`n_ipv4_parse_ascii` ⚠、`n_unquote_ascii` ⚠、`n_url_quote_ascii` ⚠、`n_yf_adapter` ⚠、`sock_accept` ⚠、`sock_close` ⚠、`sock_recv` ⚠、`sock_send` ⚠、`url_hexv`

**`src/runtime/rt_builtins.cpp`**

- `pyl`：`base_prefixed` ⚠、`is_subtype_of`、`is_union_value` ⚠、`isinstance_impl`、`n_id` ⚠、`n_open<…>` ⚠ λ、`pyl_type_of`、`rt_reg_builtins` ⚠、`type_is_meta`、`type_layout_base`、`type_payload_base`

**`src/runtime/rt_class.cpp`**

- `pyl`：`c3_merge` ⚠ ◇、`descr_fget_name`、`descr_field_user` ⚠、`descr_self` ⚠、`list_contains`、`m_descr_du_get` ⚠、`m_descr_func` ⚠、`m_descr_isabstract` ⚠、`m_prop_field` ⚠、`n_delglobal<…>` ⚠ λ、`n_exc_match` ⚠、`n_object_new` ⚠、`n_param_names` ⚠、`n_type_delattr` ⚠、`n_type_init` ⚠、`n_type_setattr` ⚠、`rt_bind_method` ⚠、`rt_init_type_methods<…>` ⚠ λ、`rt_reg_class` ⚠、`wkind_of_pk`

**`src/runtime/rt_iter_builtins.cpp`**

- `pyl`：`minmax_fast_seq`、`n_callable` ⚠、`n_super<…>` ⚠ λ、`nat_make` ⚠、`pyl_natiter_new` ⚠

**`src/runtime/rt_lifecycle.cpp`**

- `pyl`：`default_alloc`、`lazy_name_eq`、`n_hash_slot` ⚠、`n_object_init`、`n_object_init_subclass` ⚠、`n_type_subclasses` ⚠、`new_prim_type` ⚠、`new_prim_type_with_base` ⚠、`pyl_plugin_type` ⚠、`pyl_plugin_types_destroy`、`reg_native` ⚠、`register_subclass` ⚠、`rt_register_core` ⚠
- `pyl::LazyNativeFreezeGuard`：`LazyNativeFreezeGuard`、`~LazyNativeFreezeGuard`

**`src/runtime/rt_match.cpp`**

- `pyl`：`mn_match_map` ⚠、`mn_match_posattr` ⚠、`mn_match_seq` ⚠、`mn_match_star` ⚠、`n_chr` ⚠、`n_object_getstate` ⚠、`n_ord` ⚠、`pyl_is_builtin_ord`、`round_dec_intstr` ⚠、`round_float` ⚠、`round_ndigits_i64` ⚠、`rt_init_object_attrs` ⚠、`rt_reg_async_match` ⚠

**`src/runtime/rt_reflect.cpp`**

- `pyl`：`caller_env`、`dir_collect` ⚠、`dir_str_lt`、`eval_env` ⚠、`eval_src_or_fn` ⚠、`n_dir` ⚠、`n_globals` ⚠、`n_locals` ⚠

**`src/runtime/runtime_internal.h`**

- `pyl`：`rt_reg_native` ⚠
- `pyl::ScratchMem`：`ScratchMem`、`get` ⚠、`release` ⚠、`~ScratchMem` ⚠

**`src/runtime/stdlib_gc.cpp`**

- `pyl`：`gc_disable`、`gc_enable`、`gc_get_major_threshold` ⚠、`gc_get_old_limit` ⚠、`gc_get_threshold` ⚠、`gc_get_young` ⚠、`gc_get_young_auto`、`gc_get_young_fill` ⚠、`gc_isenabled`、`gc_resize_reason_str`、`gc_resize_status_str`、`gc_set_major_threshold` ⚠、`gc_set_old_limit` ⚠、`gc_set_threshold` ⚠、`gc_set_young` ⚠、`gc_set_young_fill` ⚠、`gc_stats` ⚠、`gc_stress_minor_on`、`gc_stress_off`、`gc_stress_on`

**`src/runtime/stdlib_internal.h`**

- `pyl`：`stdlib_ec_errno` ⚠、`stdlib_mod_fn` ⚠、`stdlib_mod_num` ⚠、`stdlib_new_module` ⚠

**`src/runtime/stdlib_json.cpp`**

- `pyl`：`jf_emit_ascii_esc`、`jf_esc_str` ⚠、`jf_put` ⚠、`jf_scan_escape`、`jf_try_dump_str_direct` ⚠、`jf_write_escaped`、`jf_write_escaped_unicode_nonascii`、`json_fast_plain` ⚠ λ、`json_from_yy` ⚠ λ、`json_plain_tree` ⚠、`jy_chk` ⚠、`jy_ok` ⚠、`stdlib_reg_json` ⚠、`yy_alc_free` ⚠、`yy_alc_malloc` ⚠、`yy_alc_of`、`yy_alc_realloc` ⚠
- `pyl::JCtx`：`JCtx`、`~JCtx`

**`src/runtime/stdlib_math.cpp`**

- `pyl`：`argd` ⚠、`gcd_u128`、`i64_mag`、`int_u64_val` ⚠、`mm_acos` ⚠、`mm_acosh` ⚠、`mm_asin` ⚠、`mm_asinh` ⚠、`mm_atan` ⚠、`mm_atan2` ⚠、`mm_atanh` ⚠、`mm_cbrt` ⚠、`mm_ceil` ⚠、`mm_comb` ⚠、`mm_copysign` ⚠、`mm_cos` ⚠、`mm_cosh` ⚠、`mm_degrees` ⚠、`mm_erf` ⚠、`mm_erfc` ⚠、`mm_exp` ⚠、`mm_exp2` ⚠、`mm_expm1` ⚠、`mm_fabs` ⚠、`mm_floor` ⚠、`mm_fma` ⚠、`mm_fmod` ⚠、`mm_frexp` ⚠、`mm_gamma` ⚠、`mm_gcd` ⚠、`mm_hypot` ⚠、`mm_isclose<…>` ⚠ λ、`mm_isfinite` ⚠、`mm_isinf` ⚠、`mm_isnan` ⚠、`mm_isqrt` ⚠、`mm_kw_double` ⚠、`mm_kw_value` ⚠、`mm_ldexp` ⚠、`mm_lgamma` ⚠、`mm_log` ⚠、`mm_log10` ⚠、`mm_log1p` ⚠、`mm_log2` ⚠、`mm_modf` ⚠、`mm_nextafter` ⚠、`mm_perm` ⚠、`mm_pow` ⚠、`mm_radians` ⚠、`mm_remainder` ⚠、`mm_sin` ⚠、`mm_sinh` ⚠、`mm_sqrt` ⚠、`mm_tan` ⚠、`mm_tanh` ⚠、`mm_trunc` ⚠、`mm_ulp` ⚠、`rd_getrandbits` ⚠、`rd_randbytes` ⚠、`rd_randint` ⚠、`rd_random`、`rd_randrange` ⚠、`rd_seed` ⚠、`rd_shuffle` ⚠、`rd_uniform` ⚠、`rng_next`、`stdlib_argd` ⚠、`stdlib_reg_math_random` ⚠、`u64_gcd`

**`src/runtime/stdlib_os.cpp`**

- `pyl`：`arg_str` ⚠、`make_environ` ⚠、`narrow_result_u8` ⚠、`os_access` ⚠、`os_chmod` ⚠、`os_close_fd` ⚠、`os_cpu_count` ⚠、`os_fdopen_fd<…>` ⚠ λ、`os_getcwd` ⚠、`os_getenv` ⚠、`os_getpid` ⚠、`os_islink` ⚠、`os_listdir` ⚠、`os_lseek_fd` ⚠、`os_makedirs<…>` ⚠ λ、`os_mkdir` ⚠、`os_open_fd` ⚠、`os_putenv` ⚠、`os_random_fill`、`os_read_fd` ⚠、`os_realpath` ⚠、`os_rename` ⚠、`os_rename_impl` ⚠、`os_replace` ⚠、`os_rmdir` ⚠、`os_sep` ⚠、`os_strerror` ⚠、`os_unsetenv` ⚠、`os_urandom` ⚠、`os_write_fd` ⚠、`osp_exists` ⚠、`osp_exists_impl` ⚠、`osp_isdir` ⚠、`osp_isfile` ⚠、`osp_path` ⚠、`path_narrow` ⚠、`u8s_to_narrow` ⚠

**`src/runtime/stdlib_ospath.cpp`**

- `pyl`：`osp_abspath` ⚠、`osp_basename` ⚠、`osp_dirname` ⚠、`osp_getsize` ⚠、`osp_issep`、`osp_join` ⚠、`osp_splitext` ⚠、`osp_tail` ⚠

**`src/runtime/stdlib_subprocess.cpp`**

- `pyl`：`os_chdir` ⚠、`os_raw_stat` ⚠、`os_remove` ⚠、`os_system` ⚠、`os_utime` ⚠、`pyl_spawn_run` ⚠ λ、`spawn_fd_ge3`、`stat_result_len` ⚠、`sub_spawn` ⚠
- `pyl::SpawnEnv`：`SpawnEnv`、`~SpawnEnv`
- `pyl::SpawnTmp`：`SpawnTmp`、`~SpawnTmp`

**`src/runtime/stdlib_sys.cpp`**

- `pyl`：`current_exe_dir` ⚠、`init_venv_impl` ⚠、`loc_getpreferredencoding` ⚠、`pf_counts` ⚠、`pf_disable` ⚠、`pf_enable` ⚠、`pf_reset` ⚠、`prof_destroy`、`prof_get` ⚠、`prof_sample` ⚠、`pyl_set_argv` ⚠、`sy_audit`、`sy_exc_info` ⚠、`sy_exception`、`sy_getdefaultencoding` ⚠、`sy_getrecursionlimit` ⚠、`sy_getrefcount` ⚠、`sy_getsizeof` ⚠、`sy_ic_stats` ⚠、`sy_intern` ⚠、`sy_setrecursionlimit` ⚠、`sys_init_venv` ⚠、`wk_ref` ⚠
- `pyl::ProfState`：`ProfState`、`~ProfState`

**`src/runtime/stdlib_time.cpp`**

- `pyl`：`stdlib_now_sec`、`stdlib_reg_time` ⚠、`tm_check_fields` ⚠、`tm_clock`、`tm_from_seq` ⚠、`tm_gmtime` ⚠、`tm_localtime` ⚠、`tm_mktime` ⚠、`tm_monotonic` ⚠、`tm_seq` ⚠、`tm_seq_args` ⚠、`tm_sleep` ⚠、`tm_split`、`tm_strftime` ⚠、`tm_time`、`tm_time_ns` ⚠

**`src/runtime/struct_mod.cpp`**

- `pyl`：`n_st_calcsize` ⚠、`n_st_unpack` ⚠、`n_st_unpack_from` ⚠、`rt_register_perf_kernels` ⚠、`st_align`、`st_as_double` ⚠、`st_double_to_half` ⚠、`st_half_to_double`、`st_host_le`、`st_pack_float` ⚠、`st_pack_int` ⚠、`st_parse` ⚠、`st_parse_cached` ⚠、`st_read_uint`、`st_std_size`、`st_unpack_common` ⚠ λ、`st_valid_code`、`st_write_uint`
- `pyl::StFmt`：`StFmt`、`~StFmt` △
- `pyl::StFmtCacheEntry`：`StFmtCacheEntry`、`~StFmtCacheEntry` ⚠

**`src/runtime/zlib_mod.cpp`**

- `pyl::(匿名命名空间)`：`crc32_hw`、`crc32_pclmul`、`crc32_slice8`、`crc32_tab`、`crc_zxor3`、`z_arg_bytes` ⚠、`z_mod_fn` ⚠、`z_opt_int` ⚠、`zn_adler32<…>` ⚠ λ、`zn_crc32<…>` ⚠ λ
- `pyl::(匿名命名空间)::Crc32Tab`：`Crc32Tab`

**`src/simd/simd.h`**

- `pyl::simd`：`swiss_match_empty_inline`、`swiss_match_tag_inline`

**`src/simd/simd_dispatch.cpp`**

- `pyl::simd`：`active_backend` ⚠、`ascii_all_alnum` ⚠、`ascii_all_alpha` ⚠、`ascii_all_digits` ⚠、`ascii_all_space` ⚠、`ascii_to_lower` ⚠、`ascii_to_upper` ⚠、`backend_name`、`backend_supported` ⚠、`bytes_equal` ⚠、`clear_forced_backend` ⚠、`count_byte` ⚠、`count_u64_tagged` ⚠、`count_utf8_codepoints` ⚠、`cpu_features` ⚠、`find_any_of_4` ⚠、`find_byte` ⚠、`find_first_nonascii` ⚠、`find_substr` ⚠、`find_u64_tagged` ⚠、`has_feature` ⚠、`hash_bytes` ⚠、`is_all_zero_u64` ⚠、`is_ascii` ⚠、`latin1_to_utf8` ⚠、`rfind_byte` ⚠、`scan_tagged_ptrs` ⚠、`set_forced_backend` ⚠、`sum_int48_values` ⚠、`swiss_match_empty` ⚠、`swiss_match_tag` ⚠、`utf16_to_utf8_ascii` ⚠、`utf8_to_utf16_ascii` ⚠、`utf8_to_utf32_ascii` ⚠、`validate_and_count_utf8` ⚠、`validate_utf8` ⚠
- `pyl::simd::(匿名命名空间)`：`active_ops` ⚠、`cpuid_ex`、`detect_x86_features`、`init_simd` ⚠ λ、`ops_for_backend`、`read_xcr0`

**`src/simd/simd_internal.h`**

- `pyl::simd::detail`：`bytes_equal_tail`

**`src/simd/simd_scalar.cpp`**

- `pyl::simd::detail`：`get_scalar_ops`
- `pyl::simd::detail::(匿名命名空间)`：`scalar_ascii_all_alnum`、`scalar_ascii_all_alpha`、`scalar_ascii_all_digits`、`scalar_ascii_all_space`、`scalar_ascii_to_lower`、`scalar_ascii_to_upper`、`scalar_bytes_equal`、`scalar_count_byte`、`scalar_count_u64_tagged`、`scalar_count_utf8_codepoints`、`scalar_find_any_of_4`、`scalar_find_byte`、`scalar_find_first_nonascii`、`scalar_find_substr`、`scalar_find_u64_tagged`、`scalar_hash_bytes`、`scalar_is_all_zero_u64`、`scalar_is_ascii`、`scalar_latin1_to_utf8`、`scalar_rfind_byte`、`scalar_scan_tagged_ptrs`、`scalar_sum_int48_values`、`scalar_swiss_match_empty`、`scalar_swiss_match_tag`、`scalar_utf16_to_utf8_ascii`、`scalar_utf8_to_utf16_ascii`、`scalar_utf8_to_utf32_ascii`、`scalar_validate_and_count_utf8`、`scalar_validate_utf8`、`scalar_validate_utf8_impl`

**`src/simd/simd_x86.cpp`**

- `pyl::simd::detail`：`get_avx2_ops`、`get_avx512_ops`、`get_sse2_ops`
- `pyl::simd::detail::(匿名命名空间)`：`avx2_ascii_all_alnum`、`avx2_ascii_all_alpha`、`avx2_ascii_all_digits`、`avx2_ascii_all_space`、`avx2_ascii_to_lower`、`avx2_ascii_to_upper`、`avx2_bytes_equal`、`avx2_count_byte`、`avx2_count_u64_tagged` ⚠、`avx2_count_utf8_codepoints`、`avx2_find_any_of_4`、`avx2_find_byte`、`avx2_find_first_nonascii`、`avx2_find_substr`、`avx2_find_u64_tagged` ⚠、`avx2_is_all_zero_u64`、`avx2_is_ascii`、`avx2_latin1_to_utf8` ⚠、`avx2_load_table`、`avx2_rfind_byte`、`avx2_scan_tagged_ptrs`、`avx2_sum_int48_values`、`avx2_utf16_to_utf8_ascii` ⚠、`avx2_utf8_to_utf16_ascii`、`avx2_utf8_to_utf32_ascii` ⚠、`avx2_validate_and_count_utf8`、`avx2_validate_utf8`、`avx2_validate_utf8_impl`、`avx512_ascii_all_alnum`、`avx512_ascii_all_alpha`、`avx512_ascii_all_digits`、`avx512_ascii_all_space`、`avx512_ascii_to_lower`、`avx512_ascii_to_upper`、`avx512_bytes_equal`、`avx512_count_byte`、`avx512_count_u64_tagged` ⚠、`avx512_count_utf8_codepoints`、`avx512_find_any_of_4`、`avx512_find_byte`、`avx512_find_first_nonascii`、`avx512_find_substr`、`avx512_find_u64_tagged` ⚠、`avx512_is_all_zero_u64`、`avx512_is_ascii`、`avx512_latin1_to_utf8` ⚠、`avx512_load_table`、`avx512_rfind_byte`、`avx512_scan_tagged_ptrs`、`avx512_sum_int48_values`、`avx512_utf16_to_utf8_ascii` ⚠、`avx512_utf8_to_utf16_ascii`、`avx512_utf8_to_utf32_ascii` ⚠、`avx512_validate_and_count_utf8`、`avx512_validate_utf8`、`avx512_validate_utf8_impl`、`rewind_incomplete_tail`、`sse2_ascii_all_alnum`、`sse2_ascii_all_alpha`、`sse2_ascii_all_digits`、`sse2_ascii_all_space`、`sse2_ascii_to_lower`、`sse2_ascii_to_upper`、`sse2_bytes_equal`、`sse2_count_byte`、`sse2_count_u64_tagged` ⚠、`sse2_count_utf8_codepoints`、`sse2_find_any_of_4`、`sse2_find_byte`、`sse2_find_first_nonascii`、`sse2_find_substr`、`sse2_find_u64_tagged` ⚠、`sse2_is_all_zero_u64`、`sse2_is_ascii`、`sse2_latin1_to_utf8` ⚠、`sse2_rfind_byte`、`sse2_scan_tagged_ptrs`、`sse2_sum_int48_values` ⚠、`sse2_swiss_match_empty`、`sse2_swiss_match_tag`、`sse2_utf16_to_utf8_ascii` ⚠、`sse2_utf8_to_utf16_ascii`、`sse2_utf8_to_utf32_ascii` ⚠、`sse2_validate_and_count_utf8`、`sse2_validate_utf8`、`sse2_validate_utf8_impl`、`tail_validate_utf8`、`x86_hash_bytes` ⚠

**`src/vm/fiber_core.cpp`**

- `pyl`：`fs_free`、`fs_init`、`fs_pop`、`fs_push`、`fs_reserve`、`vs_free`、`vs_init`、`vs_reserve`、`vs_set_top`

**`src/vm/fiber_ctx.cpp`**

- `pyl`：`align_up_checked`、`capture_stack_bounds`、`sync_conservative_stack_override`
- `pyl::FiberContext`：`FiberContext`、`create`、`destroy`、`finished`、`init_as_main` ⚠、`is_main`、`stack_high`、`stack_low`、`stack_size`、`valid`、`~FiberContext`
- `pyl::FiberContextImpl`：`FiberContextImpl`、`release_stack`、`~FiberContextImpl`
- `pyl::FiberThreadState`：`capture_current`、`restore_current`

**`src/vm/fiber_ctx.h`**

- `pyl::FiberThreadState`：`FiberThreadState`、`capture`

**`src/vm/fiber_scheduler.cpp`**

- `pyl`：`scheduler_add` ⚠、`scheduler_current_green`、`scheduler_idle`、`scheduler_init`

**`src/vm/fiber_stack.cpp`**

- `pyl`：`align_up_size_checked`、`page_size`
- `pyl::FiberStackAllocator`：`account_alloc`、`account_free`、`allocate`、`classify`、`get_stats`、`grow_commit`、`release`、`trim`

**`src/vm/fiber_stack.h`**

- `pyl::FiberStack`：`FiberStack`

**`src/vm/vm_arith.cpp`**

- `pyl`：`arith_name`、`inplace_bytearray_iadd` ⚠、`inplace_list_imul` ⚠ λ、`iop_rid`、`seq_fill_repeated`、`seq_repeat` ⚠

**`src/vm/vm_call.cpp`**

- `pyl`：`bind_args` ⚠、`bind_args_impl<…>` ⚠ λ、`missing_names`、`push_pyframe_impl` ⚠、`push_pyframe_kwroots` ⚠、`push_pyframe_kwvec` ⚠

**`src/vm/vm_coro.cpp`**

- `pyl`：`close_upvals_from` ⚠、`fib_enclosing_ctx` ⚠、`fib_ensure_ctx` ⚠、`find_open_upval` ⚠、`frame_stack_free_pages` △ ◇、`frame_stack_pop` ◇、`frame_stack_push` ⚠ ◇、`pyl_c_stack_over_budget`、`pyl_fiber_count_release`、`pyl_fiber_ctx_destroy_main`、`pyl_fiber_ctx_init_main` ⚠、`pyl_green_backedge_tick` ⚠、`pyl_green_now_ns` ⚠、`pyl_green_preempt_take` ⚠、`pyl_green_safepoint_tick` ⚠、`pyl_make_module_fn` ⚠、`pyl_new_coroutine_tmp` ⚠、`register_main_module<…>` ⚠ λ、`set_main_file` ⚠、`stack_commit_grain` λ、`stack_ensure` ⚠、`stack_grow_slow` ⚠、`stack_os_commit`、`stack_os_decommit` △、`stack_page_round`、`stack_poison_old`、`stack_release` ⚠ △、`stack_reserve` ⚠、`stack_shrink_memory` ⚠ △、`stack_translate`

**`src/vm/vm_exc.cpp`**

- `pyl`：`errout_str`、`exc_link` ⚠、`exc_link_str` ⚠、`exc_linked_str` ⚠、`find_active_exc`、`gen_stopiter_to_runtime` ⚠、`pyl_diag_extract_line`、`pyl_error` ⚠、`pyl_error_soft` ⚠、`pyl_exc_set_args` ⚠、`pyl_make_exc` ⚠、`pyl_materialize_lazy_traceback` ⚠、`pyl_os_error` ⚠、`pyl_prepare_throw` ⚠、`pyl_set_pending_error` ⚠、`pyl_throw` ⚠、`pyl_throw_oom` ⚠、`tb_append_frame_line` ⚠、`tb_attach_frames` ⚠、`tb_format_frames` ⚠、`tb_pending_clear`、`tb_pending_push` ⚠

**`src/vm/vm_exec.cpp`**

- `—`：`pyl_jit_backedge_due` ⚠
- `pyl`：`vm_getiter_inst_gen_fast` ⚠、`vm_push_cont` ⚠

**`src/vm/vm_exec_inl.h`**

- `pyl`：`call_ic_enabled`、`call_ic_get`、`call_ic_match`、`call_ic_note` ⚠、`call_ic_shape`、`gc_backedge_due` ⚠、`gc_backedge_due_slow` ⚠、`ic_attr_ver`、`ic_fill`、`ic_opcode`、`ic_ptr_key`、`ic_shape_key`、`ics_alloc` ⚠、`ics_at_save` ⚠、`inst_attrs_miss_str` ⚠、`kconst_at_save` ⚠、`kname` ⚠、`kname_at` ⚠、`quicken_deopt`、`quicken_maybe_specialize` ⚠、`quicken_try` ⚠、`type_dunder_get` ⚠、`type_is_exc_base`、`type_mro_stamp`、`vm_fast_iter_next`、`vm_iter_fast_supported`、`vm_iter_spec_op`

**`src/vm/vm_exec_slow.cpp`**

- `pyl`：`op_name`、`type_dunder_fill` ⚠、`vm_call_kw_many` ⚠、`vm_get_global_slow` ⚠、`vm_local_handler_covers`、`vm_throw_init_ret_error` ⚠

**`src/vm/vm_fiber.cpp`**

- `pyl`：`ensure_ctx`、`fiber_current`、`fiber_runtime_create`、`fiber_runtime_destroy`、`fiber_set_current_main` ⚠

**`src/vm/vm_internal.h`**

- `pyl`：`check_frame_push_depth` ⚠、`chk_def` ⚠、`ci_alloc` ⚠、`ci_free`、`frame_stack_pop_fast`、`frame_stack_push_fast` ⚠、`mon_c_events_active_fast`、`stack_grow` ⚠、`vm_clear_err_pending`、`vm_is_special_inst_attr`
- `pyl::ExecDepthGuard`：`ExecDepthGuard`、`~ExecDepthGuard`
- `pyl::NativeDepthGuard`：`NativeDepthGuard`、`~NativeDepthGuard`

**`src/vm/vm_jit_bridge.cpp`**

- `—`：`pyl_jit_alloc_tuple_fast` ⚠、`pyl_jit_materialize_tuple` ⚠、`pyl_jit_write_barrier_chunk` ⚠
- `pyl`：`jit_try_alloc_tuple` ⚠、`pyl_jit_free_proto` △ ◇、`pyl_jit_try_compile`
- `pyl::(匿名命名空间)`：`ensure_jit_table` ◇、`find_or_add_slot`、`pyl_jit_try_compile_with_base`
- `pyl::vm_jit_detail`：`alloc_exec_rw` ⚠、`arena_publish` ⚠、`arena_release`、`finalize_exec_rx`、`free_exec`、`free_slab`、`jit_arena_publish_cb` ⚠、`jit_debug` λ、`jit_enabled` λ、`os_page_size` λ、`set_exec_rw`
- `pyl::vm_jit_detail::TlJitSlab`：`~TlJitSlab`

**`src/vm/vm_jit_internal.h`**

- `pyl::vm_jit_detail::JitSlab`：`JitSlab`

**`src/vm/vm_jit_template.cpp`**

- `pyl::vm_jit_detail`：`compile_template_loop` ⚠
- `pyl::vm_jit_detail::(匿名命名空间)`：`k_dbl`、`k_int`
- `pyl::vm_jit_detail::(匿名命名空间)::JitCompiler`：`JitCompiler`、`add_bail_stub` ⚠、`c_clear`、`c_cmp`、`c_fcmp`、`c_int_binop`、`c_is_dbl`、`c_kop`、`c_read`、`c_store_cmp_bool` ⚠、`c_store_single` ⚠、`c_transfer`、`c_write`、`cidx`、`cmreg`、`compile` ⚠ ◇、`compile_cached_impl` ⚠ ◇ λ、`emit_binop` ⚠、`emit_canon_xmm` ⚠、`emit_dbl_cmp_bool` ⚠、`emit_div_op` ⚠、`emit_fits48` ⚠、`emit_flush_mask` ⚠、`emit_getglobal` ⚠、`emit_inst` ⚠、`emit_jcc_pc` ⚠、`emit_jmp_pc` ⚠、`emit_load_int` ⚠、`emit_load_num` ⚠、`emit_num_binop` ⚠ λ、`emit_poll` ⚠、`emit_return_if` ⚠、`emit_return_pc` ⚠、`emit_return_pc_raw` ⚠、`emit_store_bool` ⚠、`emit_store_cmp_bool` ⚠、`emit_store_dbl` ⚠、`emit_store_int` ⚠、`emit_store_none` ⚠、`emit_truthy_al` ⚠、`supported`、`~JitCompiler`

**`src/vm/vm_prim_ctor.cpp`**

- `pyl`：`dict_ctor_key_kind`、`list_fill_nat_fast` ⚠、`list_fill_range_fast` ⚠

## 4. 清单 B：会发生重入的函数

### 4.1 确认重入（U）

| 文件 | 命名空间/类 | 函数 | 重入原语 | 路径 |
|---|---|---|---|---|
| `src/core/aio.cpp` | `pyl` | `invoke_ext_cb` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/core/aio.cpp` | `pyl` | `pyl_aio_drain_posts` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::invoke_ext_cb` |
| `src/core/aio.cpp` | `pyl` | `pyl_aio_poll_take` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::invoke_ext_cb` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_call` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_send_ser` | 脚本/native 调用入口 | `pyl::pyl_ser_dumps_buf` → `pyl::` → `pyl::pyl_call` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `pool_worker_entry` | 引擎 GC 入口 | `pyl::` → `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `pool_worker_loop` | 引擎 GC 入口 | `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `reset_vm_for_pool` | 引擎 GC 入口 | `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `run_task_on_vm` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_call` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `snapshot_vm_baseline` | 引擎 GC 入口 | `pyl::` → `pyl::gc_full` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `thread_body` | 引擎 GC 入口 | `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `thread_entry` | 引擎 GC 入口 | `pyl::` → `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `worker_run` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/core/gc.cpp` | `pyl` | `gc_check` | 引擎 GC 入口 |  |
| `src/core/gc.cpp` | `pyl` | `gc_free_adapter` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::gc_free_native` |
| `src/core/gc.cpp` | `pyl` | `gc_full` | 引擎 GC 入口 |  |
| `src/core/gc.cpp` | `pyl` | `gc_heap_destroy` | 引擎 GC 入口 |  |
| `src/core/gc.cpp` | `pyl` | `gc_minor` | 引擎 GC 入口 |  |
| `src/core/gc.cpp` | `pyl` | `pyl_gc_poll` | 引擎 GC 入口 |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_drain_finalizers_outside_gc` | 引擎 GC 入口 |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_drain_weak_callbacks` | 引擎 GC 入口 |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_all` | 引擎 GC 入口 |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_instance` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::inst_free_ext` |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_native` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_payload` | 引擎 GC 入口 |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_plugin` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_on_finalize` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_trygetattr` | 脚本/native 调用入口 | `pyl::try_call_swallows` → `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_instance_get` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `try_call_swallows` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/core/obj_compare.cpp` | `pyl` | `instance_cmp_chain` | 脚本/native 调用入口 | `pyl::instance_cmp_chain` → `pyl::instance_cmp_chain` → `pyl::pyl_call` |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_eq` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/core/obj_containers.cpp` | `pyl` | `inst_free_ext` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/core/serialize.cpp` | `pyl` | `pyl_ser_dumps` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_call` |
| `src/core/serialize.cpp` | `pyl` | `pyl_ser_dumps_buf` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_call` |
| `src/core/serialize.cpp` | `pyl::(匿名命名空间)::SerEnc` | `enc` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/core/thread_shared_internal.h` | `pyl` | `ts_park_wait<…>` | 引擎 GC 入口 | `pyl::pyl_gc_poll` |
| `src/core/thread_shared_internal.h` | `pyl` | `ts_q_wait` | 引擎 GC 入口 | `pyl::pyl_gc_poll` |
| `src/core/ts_queue.cpp` | `pyl` | `m_ts_acquire<…>` | 引擎 GC 入口 | `void pyl::ts_q_wait<pyl::m_ts_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_queue.cpp` | `pyl` | `m_ts_put<…>` | 引擎 GC 入口 | `void pyl::ts_q_wait<pyl::m_ts_put` → `pyl::pyl_gc_poll` |
| `src/core/ts_queue.cpp` | `pyl` | `m_ts_recv<…>` | 引擎 GC 入口 | `void pyl::ts_q_wait<pyl::m_ts_recv` → `pyl::pyl_gc_poll` |
| `src/core/ts_queue.cpp` | `pyl` | `m_ts_reserve<…>` | 引擎 GC 入口 | `void pyl::ts_q_wait<pyl::m_ts_reserve` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_barrier_wait<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_barrier_wait` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_cond_wait<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_cond_wait` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_event_wait<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_event_wait` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_latch_wait<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_latch_wait` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_mutex_acquire<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_mutex_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_recursive_acquire<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_recursive_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_rw_read_acquire<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_rw_read_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_rw_write_acquire<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_rw_write_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_sem_acquire<…>` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::m_ts_sync_sem_acquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `m_ts_sync_spin_acquire` | 引擎 GC 入口 | `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl` | `ts_cond_bound_reacquire` | 引擎 GC 入口 | `int pyl::ts_park_wait<pyl::ts_cond_bound_reacquire` → `pyl::pyl_gc_poll` |
| `src/core/ts_sync.cpp` | `pyl::TsCondRelockGuard` | `~TsCondRelockGuard` | 引擎 GC 入口 | `pyl::ts_cond_bound_reacquire` → `int pyl::ts_park_wait<pyl::ts_cond_bound_reacquire` → `pyl::pyl_gc_poll` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `Engine` | 脚本/native 调用入口 | `pyl::vm_create` → `pyl::vm_bootstrap` → `pyl::rt_run_prelude` → `pyl::pyl_call` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `asyncio_run_fn` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `guarded_env` | 宿主 std::function 回调 |  |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `run_file` | 宿主 std::function 回调 | `pylua::Engine::guarded_env` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `run_source` | 宿主 std::function 回调 | `pylua::Engine::guarded_env` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `~Engine` | 引擎 GC 入口 | `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `collect_full` | mm 回收入口 Heap::collect_full |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `collect_minor` | mm 回收入口 Heap::collect_minor |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `destroy_all` | mm 回收入口 Heap::destroy_all |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `destroy_young_cb` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::gc_free_adapter` → `pyl::gc_free_native` |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `drain_finalizers` | mm 回收入口 Heap::drain_finalizers |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `major_step` | mm 回收入口 Heap::major_step |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `safepoint` | mm 回收入口 Heap::safepoint |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `start_major` | mm 回收入口 Heap::start_major |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `sweep_large_young` | mm 回收入口 Heap::sweep_large_young |  |
| `src/mm/gc.cpp` | `pyl::mm::Heap` | `~Heap` | mm 回收入口 Heap::~Heap |  |
| `src/mm/gc.h` | `pyl::mm::Heap` | `drain_pending_finalizers` | mm 回收入口 Heap::drain_pending_finalizers |  |
| `src/mm/immix.cpp` | `pyl::mm::ImmixSpace` | `for_each_object` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::mm::Heap::destroy_young_cb` → `pyl::gc_free_adapter` → `pyl::gc_free_native` |
| `src/mm/immix.cpp` | `pyl::mm::ImmixSpace` | `sweep` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::gc_free_adapter` → `pyl::gc_free_native` |
| `src/mm/old_space.cpp` | `pyl::mm::OldSpace` | `destroy` | mm 回收入口 OldSpace::destroy |  |
| `src/mm/old_space.cpp` | `pyl::mm::OldSpace` | `sweep` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::mm::OldSpace::sweep_step` → `pyl::gc_free_adapter` → `pyl::gc_free_native` |
| `src/mm/old_space.cpp` | `pyl::mm::OldSpace` | `sweep_step` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::gc_free_adapter` → `pyl::gc_free_native` |
| `src/mm/old_space.h` | `pyl::mm::OldSpace` | `~OldSpace` | mm 回收入口 OldSpace::~OldSpace |  |
| `src/pyl_vm.h` | `pyl` | `gc_safepoint` | 引擎 GC 入口 |  |
| `src/runtime/blocking_mod.cpp` | `pyl` | `pyl_blocking_run_sync` | swapcontext 纤程切换 | `pyl::pyl_fiber_external_wait` → `pyl::fiber_external_wait_impl` → `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` |
| `src/runtime/blocking_mod.cpp` | `pyl` | `pyl_native_invoke` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/executor_mod.cpp` | `pyl::(匿名命名空间)` | `ex_call` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/runtime/executor_mod.cpp` | `pyl::(匿名命名空间)` | `worker_thread_entry` | 脚本/native 调用入口 | `pyl::pyl_run_source` → `pyl::pyl_run_source` → `pyl::pyl_run_function` → `pyl::pyl_pcall` |
| `src/runtime/executor_mod.cpp` | `pyl::(匿名命名空间)::WorkerVmDeleter` | `operator()` | 引擎 GC 入口 | `pyl::vm_destroy` → `pyl::gc_free_all` |
| `src/runtime/fiber_core.cpp` | `pyl` | `nf_resume` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/fiber_core.cpp` | `pyl` | `nf_yield` | swapcontext 纤程切换 | `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_event_mod.cpp` | `pyl` | `nf_external_wait` | swapcontext 纤程切换 | `pyl::fiber_external_wait_impl` → `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `fiber_event_wait_impl` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `fiber_external_wait_impl` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `green_suspend_current` | swapcontext 纤程切换 | `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `green_timer_invoke` | 脚本/native 调用入口 | `pyl::pyl_call_status` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_io_wait` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_sched_run<…>` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_sched_sleep` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_sched_wait` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_wq_wait` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `nf_wq_wait_event` | swapcontext 纤程切换 | `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `pyl_fiber_event_wait` | swapcontext 纤程切换 | `pyl::fiber_event_wait_impl` → `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/fiber_sched.cpp` | `pyl` | `pyl_fiber_external_wait` | swapcontext 纤程切换 | `pyl::fiber_external_wait_impl` → `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/runtime/import.cpp` | `pyl` | `exec_module_proto` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/import.cpp` | `pyl` | `import_pil_module<…>` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/import.cpp` | `pyl` | `n_import<…>` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_import_module` → `pyl::import_pil_module` |
| `src/runtime/import.cpp` | `pyl` | `n_import_from<…>` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/import.cpp` | `pyl` | `n_import_rel<…>` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/import.cpp` | `pyl` | `pyl_import_module` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::import_pil_module` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `starmap_call_item` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `pyl_ext_plugin_call` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `pyl_vm_state_destroy` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_gc_poll` | 引擎 GC 入口 | `pyl::pyl_gc_poll` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_isinstance` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_new_exception` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_pcall` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_pcall_kw` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_pcall_native` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::x_pcall_native_adapter` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_pcall_native_adapter` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_raise_exception` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_vm_state_set` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_blocking_call` | swapcontext 纤程切换 | `pyl::pyl_blocking_run_sync` → `pyl::pyl_fiber_external_wait` → `pyl::fiber_external_wait_impl` → `pyl::green_suspend_current` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_fiber_event_wait` | swapcontext 纤程切换 | `pyl::pyl_fiber_event_wait` → `pyl::fiber_event_wait_impl` → `pyl::green_suspend_current` → `pyl::FiberContext::switch_to` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_import_module` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_import_module` → `pyl::import_pil_module` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_new_exception_type` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `ext_trampoline` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `n_loadlib` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `plugin_enter_trampoline` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `plugin_exit_trampoline` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `prot_call` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::prot_call_adapter` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `prot_call_adapter` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_bool` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_buffer` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_contains` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_delattr` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_delitem` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_equal` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_getattr` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_getitem` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_hash` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_iter` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_len` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_next` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_repr` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_setattr` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_setitem` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `pyl_ext_hook_str` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/runtime/lru_mod.cpp` | `pyl` | `lru_call<…>` | 脚本/native 调用入口 | `pyl::lru_call` → `pyl::pyl_call_kw` |
| `src/runtime/methods_misc.cpp` | `pyl` | `method_trampoline<…>` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_native_invoke` |
| `src/runtime/methods_misc.cpp` | `pyl` | `pyl_throw_module_exc` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `agen_call_helper` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `gen_close_guarded` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_agen_aclose` | 脚本/native 调用入口 | `pyl::agen_call_helper` → `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_agen_anext` | 脚本/native 调用入口 | `pyl::agen_call_helper` → `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_agen_asend` | 脚本/native 调用入口 | `pyl::agen_call_helper` → `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_agen_athrow` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_gen_close` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_gen_send` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_gen_throw` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_list_sort<…>` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `make_genexit` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/methods_seq.cpp` | `pyl` | `pyl_gen_close_for_gc` | 脚本/native 调用入口 | `pyl::gen_close_guarded` → `pyl::pyl_resume` |
| `src/runtime/methods_seq.cpp` | `pyl` | `pyl_genexit_new` | 脚本/native 调用入口 | `pyl::make_genexit` → `pyl::pyl_call` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_branch_event` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_call_event` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_dispatch` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_exception_handled` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_instruction_head` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_native_call` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_native_shim` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_native_invoke` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_py_start` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_raise_landing` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_return_event` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_stop_iteration` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_unwind_frame` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_yield_event` | 脚本/native 调用入口 | `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/runtime/prelude.cpp` | `pyl` | `exec_std_module` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/prelude.cpp` | `pyl` | `pyl_import_embedded` | 脚本/native 调用入口 | `pyl::exec_std_module` → `pyl::pyl_call` |
| `src/runtime/prelude.cpp` | `pyl` | `pyl_load_stdlib` | 脚本/native 调用入口 | `pyl::rt_run_prelude` → `pyl::pyl_call` |
| `src/runtime/prelude.cpp` | `pyl` | `pyl_run_threads_module` | 脚本/native 调用入口 | `pyl::run_script_module` → `pyl::exec_std_module` → `pyl::pyl_call` |
| `src/runtime/prelude.cpp` | `pyl` | `rt_run_prelude` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/prelude.cpp` | `pyl` | `run_script_module` | 脚本/native 调用入口 | `pyl::exec_std_module` → `pyl::pyl_call` |
| `src/runtime/regex_compile.cpp` | `pyl` | `re_compile_wrapped<…>` | 脚本/native 调用入口 | `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/regex_internal.h` | `pyl` | `re_iter_all（重载 (pyl::VM&, pyl::Regex*, pyl::SubjV const&, pyl::re_sub_commo）` | 脚本/native 调用入口 | `pyl::re_sub_common` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `re_arg_pattern` | 脚本/native 调用入口 | `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `re_sub_common<…>` | 脚本/native 调用入口 | `void pyl::re_iter_all<pyl::re_sub_common` → `pyl::re_sub_common` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rm_findall` | 脚本/native 调用入口 | `pyl::rn_findall` → `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rm_finditer` | 脚本/native 调用入口 | `pyl::rn_finditer` → `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rm_split` | 脚本/native 调用入口 | `pyl::rn_split` → `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rm_sub` | 脚本/native 调用入口 | `pyl::rn_sub` → `pyl::re_sub_common` → `void pyl::re_iter_all<pyl::re_sub_common` → `pyl::re_sub_common` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rm_subn` | 脚本/native 调用入口 | `pyl::re_sub_common` → `void pyl::re_iter_all<pyl::re_sub_common` → `pyl::re_sub_common` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rn_compile<…>` | 脚本/native 调用入口 | `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rn_findall<…>` | 脚本/native 调用入口 | `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rn_finditer<…>` | 脚本/native 调用入口 | `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rn_split<…>` | 脚本/native 调用入口 | `pyl::re_arg_pattern` → `pyl::re_compile_wrapped` → `pyl::re_compile_wrapped` → `pyl::pyl_throw_module_exc` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rn_sub` | 脚本/native 调用入口 | `pyl::re_sub_common` → `void pyl::re_iter_all<pyl::re_sub_common` → `pyl::re_sub_common` → `pyl::pyl_call` |
| `src/runtime/regex_mod.cpp` | `pyl` | `rt_register_re` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_async.cpp` | `pyl` | `aio_drain_posts_bi` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_aio_drain_posts` → `pyl::invoke_ext_cb` |
| `src/runtime/rt_async.cpp` | `pyl` | `aio_poll_take` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_aio_poll_take` → `pyl::invoke_ext_cb` |
| `src/runtime/rt_async.cpp` | `pyl` | `gen_step_resume` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_await_iter` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_gen_enter` | 脚本/native 调用入口 | `pyl::gen_step_resume` → `pyl::pyl_resume` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_gen_finish` | 脚本/native 调用入口 | `pyl::gen_step_resume` → `pyl::pyl_resume` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_gen_step` | 脚本/native 调用入口 | `pyl::gen_step_resume` → `pyl::pyl_resume` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_yf_send` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/rt_async.cpp` | `pyl` | `n_yf_throw` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_async.cpp` | `pyl` | `pyl_yield_from_step` | 脚本/native 调用入口 | `pyl::pyl_resume` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_import_star` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_import_module` → `pyl::import_pil_module` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_reduce` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_sorted<…>` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `pyl_resume_native_kind` | 脚本/native 调用入口 |  |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `n_call_slot` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `n_class_getitem` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `n_generic_base` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_import_module` → `pyl::import_pil_module` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `n_type_or` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `n_type_ror` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `rt_lazy_register_native_module` | 脚本/native 调用入口 | `pyl::rt_register_re` → `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `vm_bootstrap` | 脚本/native 调用入口 | `pyl::rt_run_prelude` → `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `vm_create<…>` | 脚本/native 调用入口 | `pyl::vm_bootstrap` → `pyl::rt_run_prelude` → `pyl::pyl_call` |
| `src/runtime/rt_lifecycle.cpp` | `pyl` | `vm_destroy` | 引擎 GC 入口 | `pyl::gc_free_all` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_breakpoint` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_compile` | 脚本/native 调用入口 | `pyl::raise_syntax` → `pyl::pyl_call` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_eval` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_exec` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `raise_syntax` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `sy_breakpointhook` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/stdlib_gc.cpp` | `pyl` | `gc_collect` | 引擎 GC 入口 | `pyl::gc_full` |
| `src/runtime/stdlib_gc.cpp` | `pyl` | `gc_collect_minor` | 引擎 GC 入口 | `pyl::gc_minor` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_factorial` | 引擎 GC 入口 | `pyl::pyl_gc_poll` |
| `src/runtime/stdlib_os.cpp` | `pyl` | `stdlib_reg_os` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl` | `rt_register_zlib` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `z_gzip_decompress<…>` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `z_inflate_stream` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `z_raw_deflate_f` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `zn_compress<…>` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `zn_decompress<…>` | 脚本/native 调用入口 | `pyl::` → `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/runtime/zlib_mod.cpp` | `pyl::(匿名命名空间)` | `zthrow` | 脚本/native 调用入口 | `pyl::pyl_throw_module_exc` → `pyl::pyl_call` |
| `src/vm/fiber_ctx.cpp` | `pyl` | `posix_fiber_entry` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/vm/fiber_ctx.cpp` | `pyl` | `raw_switch_to` | swapcontext 纤程切换 |  |
| `src/vm/fiber_ctx.cpp` | `pyl::FiberContext` | `switch_to` | swapcontext 纤程切换 | `pyl::raw_switch_to` |
| `src/vm/fiber_ctx.cpp` | `pyl::FiberContextImpl` | `finish_and_switch` | swapcontext 纤程切换 | `pyl::raw_switch_to` |
| `src/vm/fiber_scheduler.cpp` | `pyl` | `scheduler_run` | swapcontext 纤程切换 | `pyl::fiber_runtime_resume` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/vm/fiber_scheduler.cpp` | `pyl` | `scheduler_tick` | swapcontext 纤程切换 | `pyl::fiber_runtime_yield` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/vm/fiber_scheduler.cpp` | `pyl` | `scheduler_yield` | swapcontext 纤程切换 | `pyl::fiber_runtime_yield` → `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/vm/vm_arith.cpp` | `pyl` | `dunder_arith` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/vm/vm_call.cpp` | `pyl` | `precall` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `push_pyframe` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_call` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_call_kw` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_call_status` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_pcall` | 脚本/native 调用入口 |  |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_pcall_native` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/vm/vm_coro.cpp` | `pyl` | `coroutine_entry_body` | 脚本/native 调用入口 | `pyl::push_pyframe` |
| `src/vm/vm_coro.cpp` | `pyl` | `fiber_coroutine_entry` | 脚本/native 调用入口 | `pyl::coroutine_entry_body` → `pyl::push_pyframe` |
| `src/vm/vm_coro.cpp` | `pyl` | `fiber_run_cleanup` | 脚本/native 调用入口 | `pyl::pyl_call_status` |
| `src/vm/vm_coro.cpp` | `pyl` | `mon_py_resume_guarded` | 脚本/native 调用入口 | `pyl::mon_py_start` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_resume` | 脚本/native 调用入口 |  |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_run_function` | 脚本/native 调用入口 | `pyl::pyl_pcall` |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_run_proto` | 脚本/native 调用入口 | `pyl::pyl_run_function` → `pyl::pyl_pcall` |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_run_source` | 脚本/native 调用入口 | `pyl::pyl_run_function` → `pyl::pyl_pcall` |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_run_source_env` | 脚本/native 调用入口 | `pyl::pyl_run_function` → `pyl::pyl_pcall` |
| `src/vm/vm_exc.cpp` | `pyl` | `unwind_find` | 脚本/native 调用入口 | `pyl::mon_unwind_frame` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_exec.cpp` | `pyl` | `pylV_execute` | 字节码解释器 pylV_execute |  |
| `src/vm/vm_exec.cpp` | `pyl` | `vm_foriter_try_fast` | 引擎 GC 入口 | `pyl::gc_safepoint_blocked` |
| `src/vm/vm_exec_inl.h` | `pyl` | `vm_call_native_fast_store` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） | `pyl::pyl_native_fast_invoke` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_foriter_step_generic` | 引擎 GC 入口 | `pyl::gc_safepoint_blocked` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_forloop_step_generic` | 引擎 GC 入口 | `pyl::gc_safepoint_blocked` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_handle_exception_landing` | 脚本/native 调用入口 | `pyl::mon_raise_landing` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_land_current_error` | 脚本/native 调用入口 | `pyl::vm_try_land_same_frame` → `pyl::mon_exception_handled` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_local_raise_fmt` | 脚本/native 调用入口 | `pyl::vm_local_raise_msg` → `pyl::vm_try_land_same_frame` → `pyl::mon_exception_handled` → `pyl::mon_dispatch` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_local_raise_msg` | 脚本/native 调用入口 | `pyl::vm_try_land_same_frame` → `pyl::mon_exception_handled` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_call_list` | 脚本/native 调用入口 | `pyl::precall` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_raise` | 脚本/native 调用入口 | `pyl::pyl_call` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_tailcall` | 脚本/native 调用入口 | `pyl::pyl_call_kw` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_raise_in_vm_exc` | 脚本/native 调用入口 | `pyl::vm_handle_exception_landing` → `pyl::mon_raise_landing` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_raise_in_vm_msg` | 脚本/native 调用入口 | `pyl::vm_raise_in_vm_exc` → `pyl::vm_handle_exception_landing` → `pyl::mon_raise_landing` → `pyl::mon_dispatch` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_try_land_same_frame` | 脚本/native 调用入口 | `pyl::mon_exception_handled` → `pyl::mon_dispatch` → `pyl::pyl_pcall` |
| `src/vm/vm_fiber.cpp` | `pyl` | `fiber_entry_trampoline` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/vm/vm_fiber.cpp` | `pyl` | `fiber_runtime_resume` | swapcontext 纤程切换 | `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/vm/vm_fiber.cpp` | `pyl` | `fiber_runtime_yield` | swapcontext 纤程切换 | `pyl::FiberContext::switch_to` → `pyl::raw_switch_to` |
| `src/vm/vm_internal.h` | `pyl` | `gc_safepoint_blocked` | 引擎 GC 入口 |  |
| `src/vm/vm_internal.h` | `pyl` | `pyl_native_fast_invoke` | 调用外部代码（native fn/插件钩子/宿主回调/纤程入口） |  |
| `src/vm/vm_jit_bridge.cpp` | `pyl` | `pyl_jit_run` | 执行 JIT 生成代码 | `pyl::` |
| `src/vm/vm_jit_bridge.cpp` | `pyl` | `pyl_jit_try_run` | 执行 JIT 生成代码 | `pyl::` |
| `src/vm/vm_jit_bridge.cpp` | `pyl::(匿名命名空间)` | `pyl_jit_exec` | 执行 JIT 生成代码 |  |
| `src/vm/vm_native_fast.cpp` | `pyl` | `vm_try_native_fast` | 脚本/native 调用入口 |  |

### 4.2 条件重入（C）

“触发闸门”列是按操作数分派的函数名，其含义见 §4.3；到达闸门的路径见附录 B。

#### 4.2.1 常见触发：操作数为普通用户实例 / 可调用对象即执行用户代码

| 文件 | 命名空间/类 | 函数 | 触发闸门 |
|---|---|---|---|
| `src/compiler/serial.cpp` | `pyl` | `pyl_deserialize` | `dict_del`、`dict_get` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_mod_classes` | `dict_set` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_recv_ser` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_result_ser` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_send` | `pyl_strvalue` |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `n_watch_ser` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/channel.cpp` | `pyl::(匿名命名空间)` | `worker_str` | `pyl_strvalue` |
| `src/core/decimal.cpp` | `pyl` | `dec_abs` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_arith` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_cmp_values` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_construct` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_after_register` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_alloc` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_build_sets` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_current` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_default_traps` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_ctx_new_value` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_divmod` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_eq_values` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_from_cstr_exact` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_from_double_exact` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_from_int_exact` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_hash` | `dict_get`、`dict_set`、`pyl_hash`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_operand_or_null` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_sci_str_ctx` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_signal_check` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/decimal.cpp` | `pyl` | `dec_to_repr` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_to_str` | `dict_set` |
| `src/core/decimal.cpp` | `pyl` | `dec_unary` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/core/gc_finalize.cpp` | `pyl` | `gc_free_coroutine` | `dict_del`、`dict_get`、`pyl_eq` |
| `src/core/obj_attr_get.cpp` | `pyl` | `call_annotate` | `call_annotate` |
| `src/core/obj_attr_get.cpp` | `pyl` | `func_annotations` | `call_annotate` |
| `src/core/obj_attr_get.cpp` | `pyl` | `module_annotations` | `call_annotate`、`pyl_setattr` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_code_from_proto` | `pyl_code_from_proto` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_getattr` | `pyl_getattr` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_getattr_default` | `pyl_getattr_default` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_getattr_impl` | `pyl_getattr_impl` |
| `src/core/obj_attr_get.cpp` | `pyl` | `pyl_trygetitem` | `pyl_trygetitem` |
| `src/core/obj_attr_get.cpp` | `pyl` | `type_annotations` | `call_annotate` |
| `src/core/obj_attr_get.cpp` | `pyl` | `type_getattr_default` | `call_annotate`、`descr_get_call` |
| `src/core/obj_attr_get.cpp` | `pyl` | `type_getattr_default_cb` | `call_annotate`、`descr_get_call` |
| `src/core/obj_attr_get.cpp` | `pyl` | `type_getattr_default_protected` | `call_annotate`、`descr_get_call` |
| `src/core/obj_attr_get.cpp` | `pyl` | `type_getset_attr` | `call_annotate` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `builtin_clsdict_resolve` | `descr_get_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_class_get` | `descr_get_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_del_call` | `descr_del_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_del_call_fn` | `descr_del_call_fn` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_field_get` | `pyl_truthy` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_get_call` | `descr_get_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `descr_set_call` | `descr_set_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `meta_data_descr_get` | `descr_get_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `pyl_descr_set_call_fn` | `pyl_descr_set_call_fn` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `pyl_lookup_special` | `descr_get_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl` | `super_getattr<…>` | `descr_get_call` |
| `src/core/obj_attr_mut.cpp` | `pyl` | `bind_setattro_hook` | `descr_get_call` |
| `src/core/obj_attr_mut.cpp` | `pyl` | `pyl_delattr` | `pyl_delattr` |
| `src/core/obj_attr_mut.cpp` | `pyl` | `pyl_inst_delattr_generic` | `descr_del_call`、`descr_del_call_fn` |
| `src/core/obj_attr_mut.cpp` | `pyl` | `pyl_inst_setattr_generic` | `pyl_inst_setattr_generic` |
| `src/core/obj_attr_mut.cpp` | `pyl` | `pyl_setattr` | `pyl_setattr` |
| `src/core/obj_compare.cpp` | `pyl` | `cmpkey_order` | `create_class_impl`、`dict_del`、`dict_get`、`dict_set` 等 31 个；另有罕见路径 |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_cmp` | `pyl_cmp` |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_dictview_as_set` | `dict_set` |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_hash` | `pyl_hash` |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_ne` | `pyl_ne` |
| `src/core/obj_compare.cpp` | `pyl` | `pyl_set_subset` | `dict_get` |
| `src/core/obj_containers.cpp` | `pyl` | `set_add` | `set_add` |
| `src/core/obj_containers.cpp` | `pyl` | `set_has` | `set_has` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_add_if_absent` | `dict_add_if_absent` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_add_if_absent_slow<…>` | `dict_add_if_absent_slow` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_del` | `dict_del` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_del_int_no_rehash` | `dict_del`、`pyl_eq` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_del_slow<…>` | `dict_del_slow` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_find_index` | `dict_find_index` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_find_index_slow<…>` | `dict_find_index_slow` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_get` | `dict_get` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_get_slow<…>` | `dict_get_slow` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_merge_plain` | `pyl_eq` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_set` | `dict_set` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_set_slow<…>` | `dict_set_slow` |
| `src/core/obj_dict.cpp` | `pyl` | `set_add_str` | `dict_add_if_absent` |
| `src/core/obj_iter.cpp` | `pyl` | `iternext_status` | `iternext_status` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_cmp` | `pyl_cmp` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_contains` | `pyl_contains` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_contains` | `pyl_contains` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_eq` | `pyl_eq` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_getattr` | `pyl_getattr` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_getitem` | `pyl_getitem` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_getiter` | `pyl_getiter` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_getiter` | `pyl_getiter` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_iternext` | `pyl_iternext` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_iternext` | `pyl_iternext` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_len` | `pyl_len` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_len` | `pyl_len` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_ne` | `pyl_ne` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_truthy` | `pyl_truthy` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_truthy` | `pyl_truthy` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_trygetattr` | `pyl_trygetattr` |
| `src/core/obj_iter.cpp` | `pyl` | `pyl_trygetitem` | `pyl_trygetitem` |
| `src/core/obj_memview.cpp` | `pyl` | `mv_eq_buffer` | `pyl_eq` |
| `src/core/obj_memview.cpp` | `pyl` | `mv_eq_impl` | `pyl_eq` |
| `src/core/obj_memview.cpp` | `pyl` | `mv_pack_one` | `pyl_truthy` |
| `src/core/obj_memview.cpp` | `pyl` | `mv_setitem_pack` | `pyl_truthy` |
| `src/core/obj_memview.cpp` | `pyl` | `pyl_new_memview` | `pyl_new_memview` |
| `src/core/obj_slice.cpp` | `pyl` | `bytearray_assign_slice<…>` | `pyl_getiter`、`pyl_iternext` |
| `src/core/obj_slice.cpp` | `pyl` | `list_assign_slice` | `pyl_getiter`、`pyl_iternext` |
| `src/core/obj_subscript.cpp` | `pyl` | `arr_assign_slice_impl` | `pyl_getiter`、`pyl_iternext` |
| `src/core/obj_subscript.cpp` | `pyl` | `pyl_delitem` | `pyl_delitem` |
| `src/core/obj_subscript.cpp` | `pyl` | `pyl_getitem` | `pyl_getitem` |
| `src/core/obj_subscript.cpp` | `pyl` | `pyl_setitem` | `pyl_setitem` |
| `src/core/repr.cpp` | `pyl` | `pyl_repr` | `pyl_repr` |
| `src/core/repr.cpp` | `pyl` | `pyl_strvalue` | `pyl_strvalue` |
| `src/core/repr.cpp` | `pyl` | `repr_impl` | `repr_impl` |
| `src/core/serialize.cpp` | `pyl` | `pyl_ser_loads` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/serialize.cpp` | `pyl` | `pyl_ser_loads_buf` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/serialize.cpp` | `pyl` | `ser_decode` | `dict_del`、`dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/serialize.cpp` | `pyl::(匿名命名空间)::SerDec` | `dec` | `dict_get`、`dict_set`、`make_instance`；另有罕见路径 |
| `src/core/serialize.cpp` | `pyl::(匿名命名空间)::SerDec` | `make_instance` | `make_instance` |
| `src/core/strconv.cpp` | `pyl` | `format_value` | `format_value` |
| `src/core/strconv.cpp` | `pyl` | `str_percent_format<…>` | `pyl_getitem`、`pyl_repr`、`pyl_strvalue` |
| `src/core/ts_buffer_array.cpp` | `pyl` | `m_ts_arr_store` | `pyl_truthy` |
| `src/core/ts_buffer_array.cpp` | `pyl` | `m_ts_view` | `pyl_truthy` |
| `src/core/ts_map.cpp` | `pyl` | `m_ts_map_get` | `pyl_repr` |
| `src/core/ts_map.cpp` | `pyl` | `m_ts_map_get_str` | `pyl_repr` |
| `src/core/ts_map.cpp` | `pyl` | `pyl_thread_shared_map_get` | `pyl_repr` |
| `src/host/detail/pylua_conv.h` | `pylua::Conv<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>` | `from` | `pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `env` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `exc_text` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `global_of` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `held` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `hold` | `dict_del`、`dict_get`、`dict_set`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `land_foreign` | `dict_del`、`dict_get` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `release` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.cpp` | `pylua::Engine` | `set_error_from_exc` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `guarded_from` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `host_guard_call` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `host_guard_call` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `host_guard_call` | `dict_del`、`dict_get`、`dict_set`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `host_guard_call` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine` | `host_guard_call` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/host/pylua_api.h` | `pylua::Engine::HostLandGuard` | `recover` | `dict_del`、`dict_get` |
| `src/host/pylua_api.h` | `pylua::Engine::HostLandGuard` | `recover_foreign` | `dict_del`、`dict_get` |
| `src/pyl_roots.h` | `pyl::IterGuard` | `IterGuard` | `pyl_getiter` |
| `src/pyl_roots.h` | `pyl::IterGuard` | `next` | `pyl_iternext` |
| `src/runtime/array_mod.cpp` | `pyl` | `arr_elem_eq` | `pyl_eq` |
| `src/runtime/array_mod.cpp` | `pyl` | `arr_eq` | `pyl_eq` |
| `src/runtime/array_mod.cpp` | `pyl` | `arr_repr` | `pyl_repr` |
| `src/runtime/array_mod.cpp` | `pyl` | `arr_type_construct` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `array_ctor` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `m_arr_count<…>` | `pyl_eq` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `m_arr_extend<…>` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `m_arr_fromlist<…>` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `m_arr_index<…>` | `pyl_eq` |
| `src/runtime/array_mod.cpp` | `pyl::(匿名命名空间)` | `m_arr_remove<…>` | `pyl_eq` |
| `src/runtime/cachestore_mod.cpp` | `pyl::(匿名命名空间)` | `cs_drop_node` | `dict_del` |
| `src/runtime/cachestore_mod.cpp` | `pyl::(匿名命名空间)` | `cs_evict` | `dict_del`、`dict_get` |
| `src/runtime/cachestore_mod.cpp` | `pyl::(匿名命名空间)` | `cs_get` | `dict_del`、`dict_get`、`pyl_truthy` |
| `src/runtime/cachestore_mod.cpp` | `pyl::(匿名命名空间)` | `cs_map_del_node` | `dict_del` |
| `src/runtime/cachestore_mod.cpp` | `pyl::(匿名命名空间)` | `cs_put` | `dict_del`、`dict_get`、`dict_set` |
| `src/runtime/collections_native.cpp` | `pyl` | `dd_raise_key` | `dd_raise_key` |
| `src/runtime/collections_native.cpp` | `pyl` | `dd_update_dict` | `dict_set` |
| `src/runtime/collections_native.cpp` | `pyl` | `dd_update_kw` | `dict_set` |
| `src/runtime/collections_native.cpp` | `pyl` | `dd_update_mapping` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `deque_find` | `pyl_eq` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_copy` | `dict_set` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_get` | `dict_get` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_missing` | `pyl_defaultdict_missing` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_pop` | `dd_raise_key`、`dict_del`、`dict_get` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_popitem` | `dict_del` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_setdefault` | `dict_get`、`dict_set` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_dd_update` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_deque_count` | `pyl_eq` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_deque_extend` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_deque_extendleft` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_deque_index` | `pyl_eq` |
| `src/runtime/collections_native.cpp` | `pyl` | `m_deque_remove` | `pyl_eq` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_dd_construct` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_defaultdict_getitem` | `pyl_defaultdict_getitem` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_defaultdict_init_args` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_defaultdict_missing` | `pyl_defaultdict_missing` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_defaultdict_repr` | `pyl_repr` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_deque_new` | `dict_get`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/collections_native.cpp` | `pyl` | `pyl_deque_repr` | `pyl_repr` |
| `src/runtime/datetime_core.cpp` | `pyl` | `dt_iso_format` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `dt_offset_us` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `dt_total_us` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `m_dt_fromisoformat` | `make_timezone_offset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `m_dt_isoformat` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `make_timezone_offset` | `make_timezone_offset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `n_adopt_type` | `dict_set` |
| `src/runtime/datetime_core.cpp` | `pyl` | `n_dt_add` | `pyl_datetime_arith` |
| `src/runtime/datetime_core.cpp` | `pyl` | `n_dt_sub` | `pyl_datetime_arith` |
| `src/runtime/datetime_core.cpp` | `pyl` | `parse_iso_dt` | `make_timezone_offset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_arith` | `pyl_datetime_arith` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_cmp` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_eq` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_hash` | `pyl_hash`、`tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_repr` | `pyl_repr` |
| `src/runtime/datetime_core.cpp` | `pyl` | `pyl_datetime_str` | `tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl` | `tz_call_utcoffset` | `tz_call_utcoffset` |
| `src/runtime/decimal_mod.cpp` | `pyl` | `dec_ctx_construct` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl` | `dec_round_builtin` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_abs` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_add` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_divide` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_divideint` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_exp` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_ln` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_log10` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_logb` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_logical_and` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_logical_or` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_logical_xor` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_max` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_max_mag` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_min` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_min_mag` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_minus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_multiply` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_next_minus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_next_plus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_next_toward` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_normalize` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_plus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_quantize` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_remainder` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_remainder_near` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_rotate` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_scaleb` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_shift` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_sqrt` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_subtract` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_to_integral` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_to_integral_exact` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_c_to_integral_value` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_ceil` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_ceilfloor` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_copy` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_create_decimal` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_create_decimal_from_float` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_divmod` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_floor` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_fma` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_number_class` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_power` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_same_quantum` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_to_eng_string` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `cm_to_sci_string` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_apply` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_compare` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_compare_signal` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_compare_total` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_compare_total_impl` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_compare_total_mag` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_conjugate` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_copy` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_copy_abs` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_copy_negate` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_copy_sign` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_exp` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_finish` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_fma` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_from_float` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_is_subnormal` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_ln` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_log10` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_logb` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_logical_and` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_logical_invert` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_logical_or` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_logical_xor` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_max` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_max_mag` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_min` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_min_mag` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_minus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_next_minus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_next_plus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_next_toward` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_normalize` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_number_class` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_ops` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_plus` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_quantize` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_remainder_near` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_rotate` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_same_quantum` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_scaleb` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_shift` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_sqrt` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_to_eng_string` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_to_integral` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_to_integral_exact` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `dm_to_integral_value` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `mf_copy_context` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `mf_fmt` | `dict_get`、`dict_set`；另有罕见路径 |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `mf_getcontext` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `mf_getdefaultcontext` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `mf_use_exceptions` | `dict_set` |
| `src/runtime/decimal_mod.cpp` | `pyl::(匿名命名空间)` | `opt_ctx` | `dict_set` |
| `src/runtime/executor_mod.cpp` | `pyl::(匿名命名空间)` | `ex_mod_classes` | `dict_set` |
| `src/runtime/fiber_core.cpp` | `pyl` | `nf_local_delete` | `dict_del` |
| `src/runtime/fiber_core.cpp` | `pyl` | `nf_local_get` | `dict_get` |
| `src/runtime/fiber_core.cpp` | `pyl` | `nf_local_set` | `dict_set` |
| `src/runtime/functools_native.cpp` | `pyl` | `pyl_partial_new` | `dict_set` |
| `src/runtime/functools_native.cpp` | `pyl` | `pyl_partial_repr` | `pyl_repr` |
| `src/runtime/handles.cpp` | `pyl` | `abi_handle_identity` | `pyl_hash` |
| `src/runtime/io_native.cpp` | `pyl::(匿名命名空间)` | `m_bio_writelines` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/io_native.cpp` | `pyl::(匿名命名空间)` | `m_sio_writelines` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl` | `itertools_natiter_next` | `itertools_natiter_next` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `materialize` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_accumulate` | `pyl_getiter` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_chain_from_iterable` | `pyl_getiter` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_combinations` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_combinations_r` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_islice<…>` | `pyl_getiter` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_pairwise` | `pyl_getiter` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_permutations` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_product` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/itertools_mod.cpp` | `pyl::(匿名命名空间)` | `n_starmap` | `pyl_getiter` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `t_repr` | `pyl_repr` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_dict_set` | `dict_del`、`dict_get`、`dict_set` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_find_global` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_getattr` | `pyl_getattr` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_getitem` | `pyl_getitem` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_getiter` | `pyl_getiter` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_handle_identity` | `pyl_hash` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_iternext` | `pyl_iternext` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_kwarg` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_kwargs` | `dict_del`、`dict_get`、`dict_set`、`pyl_getitem` 等 6 个 |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_len` | `pyl_len` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_module_set` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_new_set` | `dict_del`、`dict_get`、`dict_set` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_repr_value` | `pyl_repr` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_setattr` | `pyl_setattr` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_setitem` | `pyl_setitem` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `t_str` | `pyl_strvalue` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_callable` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_compare` | `dict_del`、`dict_get`、`pyl_cmp`、`pyl_eq` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_delattr` | `dict_del`、`dict_get`、`pyl_delattr` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_delitem` | `dict_del`、`dict_get`、`pyl_delitem` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_dict_del` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_dict_get` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_dict_get_cstr` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_equal` | `dict_del`、`dict_get`、`pyl_eq` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_hash` | `dict_del`、`dict_get`、`pyl_hash` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_raise_from` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_str_value` | `pyl_strvalue` |
| `src/runtime/loadlib_internal.h` | `pyl::AbiSlotGuard` | `land` | `dict_del`、`dict_get` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_getattr` | `pyl_getattr` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_getitem` | `pyl_getitem` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_getiter` | `pyl_getiter` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_iternext` | `pyl_iternext` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_len` | `pyl_len` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_setattr` | `pyl_setattr` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_setitem` | `pyl_setitem` |
| `src/runtime/loadlib_trampoline.cpp` | `pyl` | `t_truth` | `pyl_truthy` |
| `src/runtime/lru_mod.cpp` | `pyl` | `n_lru_make` | `pyl_truthy` |
| `src/runtime/methods_bytes.cpp` | `pyl` | `m_bl_join<…>` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_bytes.cpp` | `pyl` | `m_bl_splitlines` | `pyl_truthy` |
| `src/runtime/methods_file.cpp` | `pyl` | `m_file_write` | `pyl_strvalue` |
| `src/runtime/methods_file.cpp` | `pyl` | `m_file_writelines` | `pyl_getiter`、`pyl_iternext`、`pyl_strvalue` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `coerce_setarg` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_dict_copy` | `dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_dict_get` | `dict_get` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_dict_pop` | `dict_find_index`、`pyl_repr` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_dict_setdefault` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_dict_update<…>` | `dict_set`、`pyl_eq`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_mp_copy` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_mp_get` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_mp_items` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_mp_keys` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_mp_values` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_add` | `set_add` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_copy` | `dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_difference` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_difference_update` | `dict_del`、`dict_get`、`dict_set`、`pyl_getiter` 等 5 个 |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_discard` | `dict_del` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_intersection` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_intersection_update` | `dict_del`、`dict_get`、`dict_set`、`pyl_getiter` 等 5 个 |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_isdisjoint` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_issubset` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_issuperset` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_remove` | `dict_del`、`pyl_repr` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_symdiff` | `dict_set`、`pyl_arith`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_symdiff_update` | `dict_del`、`dict_get`、`dict_set`、`pyl_getiter` 等 5 个 |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_union` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `m_set_update` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `mp_forward` | `dict_get`、`dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `set_absorb` | `dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `set_all_in` | `dict_get` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `set_copy_of` | `dict_set` |
| `src/runtime/methods_map_set.cpp` | `pyl` | `set_drop_update` | `dict_del`、`dict_get`、`dict_set`、`pyl_getiter` 等 5 个 |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_count` | `pyl_eq` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_eq` | `pyl_eq` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_getitem` | `pyl_getitem` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_iter` | `pyl_getiter` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_len` | `pyl_len` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_ne` | `pyl_ne` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_dunder_setitem` | `pyl_setitem` |
| `src/runtime/methods_memview.cpp` | `pyl` | `m_mv_index` | `pyl_eq` |
| `src/runtime/methods_misc.cpp` | `pyl` | `m_ba_extend` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_misc.cpp` | `pyl` | `m_dict_fromkeys` | `m_dict_fromkeys` |
| `src/runtime/methods_misc.cpp` | `pyl` | `m_int_from_bytes<…>` | `m_int_from_bytes` |
| `src/runtime/methods_misc.cpp` | `pyl` | `m_str_maketrans<…>` | `dict_set` |
| `src/runtime/methods_misc.cpp` | `pyl` | `m_str_translate` | `dict_get` |
| `src/runtime/methods_misc.cpp` | `pyl` | `payload_init_fill` | `payload_init_fill` |
| `src/runtime/methods_misc.cpp` | `pyl` | `payload_new` | `payload_new` |
| `src/runtime/methods_misc.cpp` | `pyl` | `slot_forward<…>` | `slot_forward` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_dv_isdisjoint` | `dict_set`、`pyl_contains`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_list_count` | `pyl_eq` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_list_extend` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_list_index` | `pyl_eq` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_list_remove` | `pyl_eq` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_tuple_count` | `pyl_eq` |
| `src/runtime/methods_seq.cpp` | `pyl` | `m_tuple_index` | `pyl_eq` |
| `src/runtime/methods_str.cpp` | `pyl` | `m_str_format` | `str_format_core` |
| `src/runtime/methods_str.cpp` | `pyl` | `m_str_join` | `pyl_getiter`、`pyl_iternext`、`pyl_strvalue` |
| `src/runtime/methods_str.cpp` | `pyl` | `m_str_splitlines<…>` | `pyl_truthy` |
| `src/runtime/methods_str.cpp` | `pyl` | `str_format_core` | `str_format_core` |
| `src/runtime/methods_str.cpp` | `pyl` | `str_format_impl` | `str_format_core` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_code_for` | `dict_get`、`dict_set`、`pyl_code_from_proto` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_at_depth` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_for` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_getattr` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_pop` | `dict_del`、`dict_get` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_pop_dead` | `dict_del`、`dict_get`、`pyl_eq` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_frame_setattr` | `pyl_truthy` |
| `src/runtime/monitoring.cpp` | `pyl` | `mon_prune_dead_frames` | `dict_del` |
| `src/runtime/monitoring.cpp` | `pyl` | `sy_current_frames` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/monitoring.cpp` | `pyl` | `sy_getframe` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/monitoring.cpp` | `pyl::MonUnwindGuard` | `~MonUnwindGuard` | `dict_del`、`dict_get` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `bisect_index` | `bisect_index` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `do_insort` | `do_insort` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_bisect_left` | `bisect_index` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_bisect_right` | `bisect_index` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heapify` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heapify_max` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heappop` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heappop_max` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heappush` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heappushpop` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heapreplace` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_heapreplace_max` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_insort_left` | `do_insort` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `n_insort_right` | `do_insort` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `seq_get` | `pyl_getitem` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `seq_len` | `pyl_len` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `siftdown` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `siftdown_max` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `siftup` | `pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `pyl` | `siftup_max` | `pyl_cmp` |
| `src/runtime/rt_async.cpp` | `pyl` | `aio_connect` | `pyl_strvalue` |
| `src/runtime/rt_async.cpp` | `pyl` | `aio_set_running_bi` | `pyl_truthy` |
| `src/runtime/rt_async.cpp` | `pyl` | `sock_connect` | `pyl_strvalue` |
| `src/runtime/rt_async.cpp` | `pyl` | `sock_listen` | `pyl_strvalue` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `cls_check_rec` | `cls_check_rec` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `meta_check_hook` | `meta_check_hook` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_base_conv` | `n_base_conv` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_bin` | `n_base_conv` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_filter` | `pyl_getiter` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_format` | `format_value` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_hash` | `pyl_hash` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_hex` | `n_base_conv` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_isinstance` | `cls_check_rec` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_len` | `pyl_len` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_map` | `pyl_getiter` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_oct` | `n_base_conv` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_pow` | `pyl_arith` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_print<…>` | `pyl_strvalue`、`pyl_truthy` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `n_repr` | `pyl_repr` |
| `src/runtime/rt_builtins.cpp` | `pyl` | `pyl_create_class_call` | `create_class_impl` |
| `src/runtime/rt_class.cpp` | `pyl` | `base_mro_entries` | `pyl_trygetattr` |
| `src/runtime/rt_class.cpp` | `pyl` | `create_class_impl<…>` | `create_class_impl` |
| `src/runtime/rt_class.cpp` | `pyl` | `descr_fill` | `pyl_trygetattr` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_deleter` | `prop_copy` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_du_del` | `m_prop_du_del` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_du_get` | `m_prop_du_get` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_du_set` | `m_prop_du_set` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_getter` | `prop_copy` |
| `src/runtime/rt_class.cpp` | `pyl` | `m_prop_setter` | `prop_copy` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_create_class` | `create_class_impl` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_delitem` | `pyl_delitem` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_descr_init` | `pyl_trygetattr` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_descr_new` | `pyl_trygetattr` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_extend` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_input` | `pyl_strvalue` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_merge` | `dict_set`、`pyl_eq` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_pyl_nt_new` | `pyl_inst_setattr_generic` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_type_call` | `n_type_call` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_type_getattribute` | `call_annotate`、`descr_get_call` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_type_new` | `create_class_impl` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_unpack` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_unpack_ex` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/rt_class.cpp` | `pyl` | `prop_copy` | `prop_copy` |
| `src/runtime/rt_class.cpp` | `pyl` | `pyl_create_class_as` | `create_class_impl` |
| `src/runtime/rt_class.cpp` | `pyl` | `pyl_descr_construct` | `pyl_trygetattr` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `fast_truthy` | `pyl_truthy` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `minmax_impl<…>` | `minmax_impl` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_all` | `pyl_getiter`、`pyl_iternext`、`pyl_truthy` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_any` | `pyl_getiter`、`pyl_iternext`、`pyl_truthy` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_count_elements` | `dict_find_index`、`dict_get`、`dict_set`、`pyl_arith` 等 6 个 |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_enumerate<…>` | `pyl_getiter` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_iter` | `pyl_getiter` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_max` | `minmax_impl` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_min` | `minmax_impl` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_next` | `pyl_iternext` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_reversed` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_sum<…>` | `natiter_next`、`pyl_arith`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `n_zip<…>` | `pyl_getiter`、`pyl_truthy` |
| `src/runtime/rt_iter_builtins.cpp` | `pyl` | `natiter_next` | `natiter_next` |
| `src/runtime/rt_match.cpp` | `pyl` | `mn_match_attr` | `pyl_trygetattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `mn_match_rest` | `dict_set`、`pyl_eq` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_abs` | `n_abs` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_delattr` | `pyl_delattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_divmod` | `pyl_arith` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_getattr` | `pyl_getattr`、`pyl_trygetattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_hasattr` | `pyl_trygetattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_issubclass` | `cls_check_rec` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_object_delattr` | `descr_del_call`、`descr_del_call_fn`、`pyl_delattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_object_getattribute` | `pyl_getattr_default` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_object_setattr` | `pyl_inst_setattr_generic`、`pyl_setattr` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_round<…>` | `n_round` |
| `src/runtime/rt_match.cpp` | `pyl` | `n_setattr` | `pyl_setattr` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_ascii` | `pyl_repr` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_assert` | `pyl_strvalue`、`pyl_truthy` |
| `src/runtime/rt_reflect.cpp` | `pyl` | `n_vars` | `pyl_getattr` |
| `src/runtime/stdlib_gc.cpp` | `pyl` | `gc_set_young_auto` | `pyl_truthy` |
| `src/runtime/stdlib_json.cpp` | `pyl` | `js_dumps<…>` | `dict_del`、`dict_get`、`json_to_yy`、`pyl_strvalue` |
| `src/runtime/stdlib_json.cpp` | `pyl` | `js_loads` | `dict_del`、`dict_get`、`pyl_strvalue` |
| `src/runtime/stdlib_json.cpp` | `pyl` | `json_to_yy` | `json_to_yy` |
| `src/runtime/stdlib_json.cpp` | `pyl` | `json_to_yy_iter` | `json_to_yy`、`pyl_strvalue` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `int_u128_val` | `pyl_arith` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_dist` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_fsum` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_lcm` | `pyl_arith` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_prod<…>` | `pyl_arith`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `mm_sumprod` | `pyl_arith`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `rd_choice` | `pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_math.cpp` | `pyl` | `rd_sample` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/runtime/stdlib_subprocess.cpp` | `pyl` | `os_stat` | `os_stat` |
| `src/runtime/stdlib_subprocess.cpp` | `pyl` | `stat_result_getitem` | `pyl_getitem` |
| `src/runtime/stdlib_sys.cpp` | `pyl` | `rt_register_stdlib` | `dict_add_if_absent` |
| `src/runtime/stdlib_sys.cpp` | `pyl` | `sy_getframeinfo` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/stdlib_sys.cpp` | `pyl` | `sy_getframemodulename` | `dict_del`、`dict_get`、`dict_set`、`pyl_code_from_proto` 等 5 个 |
| `src/runtime/struct_mod.cpp` | `pyl` | `n_st_pack` | `pyl_truthy` |
| `src/vm/vm_arith.cpp` | `pyl` | `inplace_dict_ior` | `dict_get`、`dict_set`、`pyl_getiter`、`pyl_iternext` |
| `src/vm/vm_arith.cpp` | `pyl` | `inplace_list_iadd` | `pyl_getiter`、`pyl_iternext` |
| `src/vm/vm_arith.cpp` | `pyl` | `inplace_set_binop` | `dict_del`、`dict_get`、`pyl_getiter`、`pyl_iternext` 等 6 个 |
| `src/vm/vm_arith.cpp` | `pyl` | `inplace_set_ior` | `pyl_getiter`、`pyl_iternext`、`set_add` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_arith` | `pyl_arith` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_arith` | `pyl_arith` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_arith_inplace` | `pyl_arith_inplace` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_arith_inplace` | `pyl_arith_inplace` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_unary` | `pyl_unary` |
| `src/vm/vm_arith.cpp` | `pyl` | `pyl_unary` | `pyl_unary` |
| `src/vm/vm_call.cpp` | `pyl` | `pcall_land` | `dict_del`、`dict_get` |
| `src/vm/vm_call.cpp` | `pyl` | `pyl_land_recover` | `dict_del`、`dict_get` |
| `src/vm/vm_coro.cpp` | `pyl` | `co_finalize_dead` | `dict_del`、`dict_get`、`pyl_eq` |
| `src/vm/vm_coro.cpp` | `pyl` | `pyl_print_exc` | `print_exc_safe` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exc_chain` | `print_exc_line_safe` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exc_guarded` | `print_exc_line_safe` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exc_line_guarded` | `pyl_strvalue` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exc_line_safe` | `print_exc_line_safe` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exc_safe` | `print_exc_safe` |
| `src/vm/vm_exc.cpp` | `pyl` | `print_exit_code_guarded` | `pyl_strvalue` |
| `src/vm/vm_exc.cpp` | `pyl` | `system_exit_status` | `pyl_strvalue` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_concat_generic` | `pyl_arith` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_concat_slow` | `vm_op_concat_slow` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_setfield_gen_slow` | `vm_op_setfield_gen_slow` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_op_setfield_inst_slow` | `vm_op_setfield_inst_slow` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_unpack_ex` | `pyl_getiter`、`pyl_iternext` |
| `src/vm/vm_exec_slow.cpp` | `pyl` | `vm_unpack_sequence` | `pyl_getiter`、`pyl_iternext` |
| `src/vm/vm_prim_ctor.cpp` | `pyl` | `bytes_ctor` | `pyl_getiter`、`pyl_iternext` |
| `src/vm/vm_prim_ctor.cpp` | `pyl` | `dict_fill_zip_fast<…>` | `dict_set` |
| `src/vm/vm_prim_ctor.cpp` | `pyl` | `mv_ctor` | `pyl_new_memview` |
| `src/vm/vm_prim_ctor.cpp` | `pyl` | `prim_type_call` | `prim_type_call` |

#### 4.2.2 仅罕见触发：仅当表被转为 generic、对象为插件对象等

| 文件 | 命名空间/类 | 函数 | 触发闸门 |
|---|---|---|---|
| `src/core/decimal.cpp` | `pyl` | `dec_raise` | `dec_raise` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_del_str` | `dict_del_str` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_find_index_str` | `dict_find_index_str` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_get_str` | `dict_get_str` |
| `src/core/obj_dict.cpp` | `pyl` | `dict_set_str` | `dict_set_str` |
| `src/runtime/loadlib_api_core.cpp` | `pyl` | `x_truth` | `x_truth` |
| `src/runtime/loadlib_api_v13.cpp` | `pyl` | `x_buffer_info` | `x_buffer_info` |
| `src/runtime/rt_class.cpp` | `pyl` | `n_quit` | `pyl_throw_system_exit` |
| `src/runtime/stdlib_sys.cpp` | `pyl` | `sy_exit` | `pyl_throw_system_exit` |
| `src/vm/vm_exc.cpp` | `pyl` | `pyl_throw_system_exit` | `pyl_throw_system_exit` |

### 4.3 闸门清单（按操作数分派的隐式用户代码路径）

| 闸门 | 等级 | 触发条件 |
|---|---|---|
| `bisect_index` | 常见 | bisect 的 key= 函数或序列元素为实例（比较） |
| `call_annotate` | 常见 | 调用 __annotate__ 或对注解表达式求值 |
| `cls_check_rec` | 常见 | 元类定义了 __instancecheck__/__subclasscheck__ |
| `create_class_impl` | 常见 | 创建类时执行类体、元类 __new__/__init__、__init_subclass__ |
| `dd_raise_key` | 常见 | defaultdict 的 default_factory/__missing__ 为用户函数 |
| `descr_del_call` | 常见 | 描述符 __delete__ 为用户函数 |
| `descr_del_call_fn` | 常见 | 描述符 __delete__ 为用户函数 |
| `descr_get_call` | 常见 | 描述符 __get__ 为用户函数 |
| `descr_set_call` | 常见 | 描述符 __set__ 为用户函数 |
| `dict_add_if_absent` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_add_if_absent_slow` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_del` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_del_slow` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_find_index` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_find_index_slow` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_get` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_get_slow` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_set` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `dict_set_slow` | 常见 | 键或表内已有键是实例：调用 __hash__/__eq__ |
| `do_insort` | 常见 | insort 的 key= 函数或序列元素为实例（比较） |
| `format_value` | 常见 | format() 调用 __format__/__str__，或格式串为用户对象 |
| `iternext_status` | 常见 | 迭代器是用户对象：调用其 __next__（或插件 next 钩子） |
| `itertools_natiter_next` | 常见 | itertools 迭代器对元素调用用户函数或 __next__ |
| `json_to_yy` | 常见 | json.dumps 对不可直接序列化的对象调用用户钩子/default= |
| `m_dict_fromkeys` | 常见 | 可迭代实参的 __iter__/__next__，或实例键的 __hash__/__eq__ |
| `m_int_from_bytes` | 常见 | 实参是定义了 __index__/缓冲协议的用户对象 |
| `m_prop_du_del` | 常见 | property 的 fdel 为用户函数 |
| `m_prop_du_get` | 常见 | property 的 fget 为用户函数 |
| `m_prop_du_set` | 常见 | property 的 fset 为用户函数 |
| `make_instance` | 常见 | 反序列化重建实例时调用 __setstate__/__reduce__ 等钩子 |
| `make_timezone_offset` | 常见 | 时区偏移 tzinfo 为用户子类：调用其 utcoffset() |
| `meta_check_hook` | 常见 | 元类定义了 __instancecheck__/__subclasscheck__ |
| `minmax_impl` | 常见 | min/max 的 key= 函数或元素为实例（比较/迭代） |
| `n_abs` | 常见 | 操作数是定义了 __abs__ 的实例 |
| `n_base_conv` | 常见 | int(x, base) 的 x 是定义了 __index__/__int__ 的实例 |
| `n_round` | 常见 | 操作数是定义了 __round__ 的实例 |
| `n_type_call` | 常见 | 调用类型时命中元类 __call__ |
| `natiter_next` | 常见 | 内建迭代器包装的是用户对象（__next__/用户函数） |
| `os_stat` | 常见 | 路径实参是定义了 __fspath__ 的对象，或结果包装走用户类型 |
| `payload_init_fill` | 常见 | 用户类型的 __init__ |
| `payload_new` | 常见 | 用户类型的 __new__ |
| `prim_type_call` | 常见 | 调用用户类型：执行其 __new__/__init__ |
| `print_exc_line_safe` | 常见 | 打印异常时对异常对象/消息调用 __str__ |
| `print_exc_safe` | 常见 | 打印异常时对异常对象/消息调用 __str__ |
| `prop_copy` | 常见 | 复制 property 时调用 property 类型构造（仅当该类型被替换为用户类） |
| `pyl_arith` | 常见 | 操作数是定义了 __add__ 等算术（含反射）方法的实例 |
| `pyl_arith_inplace` | 常见 | 操作数是定义了 __iadd__ 等就地算术（或反射算术）方法的实例 |
| `pyl_cmp` | 常见 | 任一操作数是定义了 __lt__/__le__/__gt__/__ge__ 的实例 |
| `pyl_code_from_proto` | 常见 | 仅当 Code 类型被替换为用户类时调用其构造 |
| `pyl_contains` | 常见 | 操作数是定义了 __contains__ 的实例（或回退到 __iter__）或插件对象 |
| `pyl_datetime_arith` | 常见 | datetime 运算的另一操作数是定义了算术方法的实例 |
| `pyl_defaultdict_getitem` | 常见 | defaultdict 的 default_factory 为用户函数（__missing__） |
| `pyl_defaultdict_missing` | 常见 | defaultdict 的 default_factory 为用户函数（__missing__） |
| `pyl_delattr` | 常见 | 属性删除命中 __delattr__/描述符 __delete__，或插件对象钩子 |
| `pyl_delitem` | 常见 | 操作数是定义了 __delitem__ 的实例或插件对象 |
| `pyl_descr_set_call_fn` | 常见 | 描述符 __set__ 为用户函数 |
| `pyl_eq` | 常见 | 任一操作数是定义了 __eq__/__ne__ 的实例或插件对象 |
| `pyl_getattr` | 常见 | 属性查找命中描述符 __get__ 或 __getattr__，或插件对象钩子 |
| `pyl_getattr_default` | 常见 | 属性查找命中描述符 __get__ 或 __getattr__ |
| `pyl_getattr_impl` | 常见 | 属性查找命中描述符 __get__ 或 __getattr__，或插件对象钩子 |
| `pyl_getitem` | 常见 | 操作数是定义了 __getitem__ 的实例或插件对象 |
| `pyl_getiter` | 常见 | 实参不是内建可迭代对象：调用其 __iter__（或插件 iter 钩子） |
| `pyl_hash` | 常见 | 操作数是定义了 __hash__ 的实例（含带实例元素的 tuple/frozenset）或插件对象 |
| `pyl_inst_setattr_generic` | 常见 | 实例定义了 __setattr__ 或描述符 __set__ |
| `pyl_iternext` | 常见 | 迭代器是用户对象：调用其 __next__ |
| `pyl_len` | 常见 | 操作数是定义了 __len__ 的实例或插件对象 |
| `pyl_ne` | 常见 | 任一操作数是定义了 __ne__/__eq__ 的实例 |
| `pyl_new_memview` | 常见 | 实参是插件对象：调用其 buffer 钩子 |
| `pyl_repr` | 常见 | 值是定义了 __str__/__repr__ 的实例或插件对象 |
| `pyl_setattr` | 常见 | 属性写入命中 __setattr__/描述符 __set__，或插件对象钩子 |
| `pyl_setitem` | 常见 | 操作数是定义了 __setitem__ 的实例或插件对象 |
| `pyl_strvalue` | 常见 | 值是定义了 __str__/__repr__ 的实例或插件对象 |
| `pyl_truthy` | 常见 | 值是定义了 __bool__/__len__ 的实例或插件对象 |
| `pyl_trygetattr` | 常见 | 属性查找命中描述符 __get__ 或 __getattr__，或插件对象钩子 |
| `pyl_trygetitem` | 常见 | 操作数是定义了 __getitem__ 的实例或插件对象 |
| `pyl_unary` | 常见 | 操作数是定义了 __neg__/__pos__/__invert__ 的实例 |
| `repr_impl` | 常见 | 值是定义了 __str__/__repr__ 的实例或插件对象 |
| `set_add` | 常见 | 元素是实例：调用 __hash__/__eq__ |
| `set_has` | 常见 | 集合元素或查询键是实例：调用 __hash__/__eq__ |
| `slot_forward` | 常见 | 转发到操作数类型的用户 dunder（__len__/__hash__/__iter__ 等） |
| `str_format_core` | 常见 | str.format 调用字段的 __format__/__str__，或属性/索引访问命中用户对象 |
| `tz_call_utcoffset` | 常见 | tzinfo 是用户子类：调用其 utcoffset() |
| `vm_op_concat_slow` | 常见 | 拼接操作数是定义了 __str__/__add__ 的实例 |
| `vm_op_setfield_gen_slow` | 常见 | 属性写入命中描述符 __set__/__setattr__ |
| `vm_op_setfield_inst_slow` | 常见 | 属性写入命中 __setattr__/描述符 __set__ |
| `dec_raise` | 罕见 | 仅当 decimal 信号异常类被替换为用户类：经 pyl_call 构造异常实例 |
| `dict_del_str` | 罕见 | 仅保留兼容、无内部调用方；generic 表回退通用路径，对实例键调用 __hash__/__eq__ |
| `dict_find_index_str` | 罕见 | 仅保留兼容、无内部调用方；generic 表回退通用路径，对实例键调用 __hash__/__eq__ |
| `dict_get_str` | 罕见 | 仅保留兼容、无内部调用方；generic 表回退通用路径，对探测环上的实例键调用 __hash__/__eq__ |
| `dict_set_str` | 罕见 | 仅保留兼容、无内部调用方；generic 表回退通用路径，对实例键调用 __hash__/__eq__ |
| `pyl_throw_system_exit` | 罕见 | 仅当 vm.exc_types[EXC_SYSTEMEXIT] 指向用户类时经 pyl_call 构造 SystemExit（脚本无法替换，实际不触发） |
| `vm_get_global_slow` | 罕见 | 仅当全局表被用户插入非 str 键而转为 generic（罕见） |
| `x_buffer_info` | 罕见 | 值为 .pil 插件对象：调用其 buffer 钩子 |
| `x_truth` | 罕见 | 值为 .pil 插件对象：调用其 bool_val/len 钩子 |

## 5. 配置差异（Windows-only / APICHECK / GC 压力档）

### 5.1 Windows-only 函数（未参与 Linux 编译，读码判定）

| 文件 | 类 | 函数 | 结论 | 说明 |
|---|---|---|---|---|
| `src/core/aio_win.cpp` | `—` | `iocp_dispatch, win_ready_apply_locked, win_wake_send, win_wake_drain, win_ready_thread_main, win_ready_ensure_thread, win_ready_kick, win_ready_process, win_poll_ready` | **A** | IOCP 完成包分发与就绪线程后端；运行于 AIO 线程，不接触 VM（文件内无任何 pyl_/gc_/vm_ 调用） |
| `src/core/channel.cpp` | `(匿名命名空间)` | `pool_worker_entry, thread_entry` | **U** | 线程入口：→ pool_worker_loop / thread_body（Linux 同名函数为 U）→ 执行线程任务脚本 |
| `src/core/channel.cpp` | `(匿名命名空间)` | `thread_create, thread_joinable_impl, thread_join_impl` | **A** | 仅 CreateThread / WaitForSingleObject / CloseHandle 等系统调用 |
| `src/core/codec.cpp` | `—` | `cp_no_default_char, win_encode_run, win_roundtrip_eq, win_decode_run, win_encode, win_stateful_decode, win_decode, pyl_console_fwrite, pyl_u8_to_wide, pyl_wide_to_u8, pyl_acp_to_wide, pyl_acp_to_u8` | **A** | 编解码 / 宽字符转换；失败路径仅 pyl_error |
| `src/core/ts_core.cpp` | `—` | `ts_win_sync_api` | **A** | 取 Windows 同步原语 API 表 |
| `src/mm/interrupt.cpp` | `—` | `mm_console_ctrl_handler` | **A** | 控制台 Ctrl 处理回调（noexcept，仅置中断标志） |
| `src/runtime/diag.cpp` | `—` | `crash_dump_filter, env_truthy` | **A** | 崩溃转储过滤器 / 环境变量解析 |
| `src/runtime/stdlib_internal.h` | `—` | `pyl_iph_silent` | **A** | 无效参数处理器（空操作） |
| `src/runtime/stdlib_os.cpp` | `(匿名命名空间)` | `u8s_to_wide, path_wide, wide_result_u8` | **A** | UTF-8 ↔ 宽字符转换 |
| `src/runtime/stdlib_ospath.cpp` | `—` | `osp_splitroot_win` | **A** | 纯字符串处理 |
| `src/runtime/stdlib_subprocess.cpp` | `—` | `pyl_spawn_run（Windows 版，L108）` | **A** | 仅 CreateProcess / 等待 / 管道读取；失败路径 pyl_error / pyl_throw_oom |
| `src/runtime/stdlib_time.cpp` | `—` | `tm_split_windows_neg` | **A** | 负时间拆分（纯计算） |
| `src/vm/fiber_ctx.cpp` | `—` | `capture_stack_bounds` | **A** | GetCurrentThreadStackLimits |
| `src/vm/fiber_ctx.cpp` | `—` | `win_fiber_entry` | **U** | Win32 Fiber 入口：→ impl->entry(arg)（fiber_entry_trampoline → 脚本） |

### 5.2 Windows 构建下结论不同的函数

| 文件 | 函数 | Linux | Windows | 说明 |
|---|---|---|---|---|
| `src/runtime/stdlib_os.cpp` | `os_rename_impl`、`os_rename`、`os_replace` | A | **U** | Windows 分支在句柄占用失败（EACCES/EBUSY/EIO/EPERM）时调用 `gc_full(vm)` 后重试 |
| `src/runtime/stdlib_subprocess.cpp` | `os_remove` | A | **U** | 同上 |

### 5.3 其它配置开关

- `PYLUA_APICHECK`（`./build.sh apicheck`）：只增加校验调用（`gc_apicheck_value`、`verify_forwarding`、`check_raw_blocks`、`pyl_str_pos_check` 等），这些校验函数均为 A，且不新增 GC 触发点；分类不变。
- `PYLUA_GC_STRESS` / `PYLUA_GC_STRESS_MINOR`：只改变**安全点处**的回收频率（每个安全点做一次 full / minor），不改变触发点集合，分配仍不触发回收；A 类结论不变。
- `PYL_VM_TRACE`、`PYLUA_EMBED_STDLIB`、`PYL_COMPUTED_GOTO`：仅影响跟踪输出 / 内嵌方式 / 解释器分发方式，不引入新的重入路径。

## 6. 方法、假设与关键发现

### 6.1 方法

1. **精确调用图**：用 clang 将 136 个内核 TU 编成带行号的 LLVM IR（`-O0 -gline-tables-only`，参数同 `build.sh release`），
   解析出 13321 个函数定义（含模板实例化、lambda、标准库内联）及全部直接调用（重载 / 模板按符号精确解析，带调用点行号与 `invoke`/landing-pad 信息）。
2. **间接调用逐点裁决**：253 个间接调用点（函数指针 / 虚调用 / `std::function`）全部做来源回溯并人工裁决：内部函数 137、`vm.alloc_fn` 宿主分配器 58、
   脚本 / native / 插件 / 宿主执行点 38、第三方库释放函数 12、JIT 代码入口 2、宿主 `std::function` 1、无目标 5。无未决项。
3. **重入原语（P）**：GC 入口（`gc_check` / `gc_minor` / `gc_full` / `pyl_gc_poll` / `gc_safepoint*` / `gc_drain_*` / `gc_free_*` / `Heap::collect_*` / `start_major` / `major_step` / `destroy_all` 等）
   + 脚本 / native / 插件 / 宿主执行点（`pylV_execute`、`pyl_call` / `pyl_pcall` / `pyl_resume` 族、native `n->fn`、插件 `pyl_obj_hooks`、`pyl_pcall_native` 回调、纤程入口）+ JIT 代码 + `swapcontext`。
4. **三分闭包**：U = 不经过闸门即可到达 P；C = 只能经闸门到达 P（含闸门自身）；A = 到不了 P。异常展开路径（landing-pad 块内的析构 / 清理调用）不计入重入闭包，只用于“⚠ 可抛”标记。
5. **闸门**：可达 P 且属于“按操作数分派的隐式钩子”的函数（人工读码确定，见 §4.3）。C 的触发条件 = 其全部前沿闸门（不经过其它闸门即可到达的闸门）。
6. **虚拟边与调用点豁免（逐条读码核实）**：
   - `prot_call` / `pyl_pcall_native` 的调用点上下文敏感化：调用方 → 实际传入的回调，而不是 → 执行器本身；
   - `for_each_object` 族高阶遍历器按调用点解析回调；
   - `Codegen::fold_const → pyl_arith` / `pyl_cmp`：操作数仅 int / double / str / bytes 字面量（`cg_expr.cpp:633`），不会分派到用户 dunder；
   - `pyl_exc_set_args` / `pyl_inst_materialize` / `pyl_os_error → dict_set_str_internal`：目标表为新建 Dict 且 `_internal` 只按 str 键探测，不跑用户代码；
   - `pyl_aio_poll_events → invoke_ext_cb`：回调为内核函数 `green_io_event_cb`（唯一调用点 `fiber_sched.cpp`）；
   - `dict_*_plain` / `dict_hash_plain_fast → pyl_hash` / `pyl_eq`：plain 键路径，不跑用户代码。

### 6.2 假设与边界

- `vm.alloc_fn`（宿主分配器，仅 `vm_create` 设置）按契约不执行脚本、不触发 GC；若宿主分配器回调进入 VM，则所有 **◇** 函数都会重入。
- `.pil` 插件钩子（`pyl_obj_hooks`）与宿主 `std::function`（`pylua::Engine::guarded_env`）视为“执行外部代码”：插件 / 宿主可经 `pyl_ApiV1` 回调脚本、触发 GC。
- 回收期间的终结器 `__del__`、弱引用回调、native / 插件对象的 free 钩子会执行用户 / 插件代码，因此 GC 入口及 `gc_free_*` 归入 U。
- 只分析内核代码；`third_party/` 视为纯 C 库（唯一例外 `swapcontext` 作为纤程切换根）。`src/ext/` 不在范围内。
- `std::function` / 模板实例化按符号合并显示；同名重载结论不同时分别列出（§4 表中带“（重载，见注）”）。

### 6.3 关键发现（与注释 / `reentry_map.py` 不一致或值得注意之处）

1. **分配层不会触发回收**：`Heap::allocate*`、`ImmixSpace::allocate` 只取空闲块 / 扩展 arena，失败返回空指针后由 `gc_alloc_oom_slow` 抛 `MemoryError`；整个分配层（`gc_alloc*`、`pyl_str_new`、`gc_pin`、`push_root`、`stack_grow` 等）为 A（⚠ 可抛）。
2. **公开的 `dict_get_str` / `dict_set_str` / `dict_del_str` / `dict_find_index_str` 在 generic 表上会回退通用路径（会重入）**：`obj_dict.cpp:1453/1612/1640/1566` 在表为 generic 时回退到 `dict_get`/`dict_set`/`dict_del`/`dict_find_index`，`dict_get_slow`（`obj_dict.cpp:421`）对探测环上每个键调用 `pyl_eq`，实例键的 `__eq__` 会执行用户代码。因此只有 `dict_*_str_internal` 变体（只按 str 键探测）才是不重入的；公开版本现已只保留兼容、无任何调用方，内核一律用 `_internal`（见 §0）。
3. **`vm_exc.cpp:93` 处注释称 `pyl_prepare_throw` 可能经 `__setattr__` 重入**，实际代码只调用 `pyl_inst_attr_get_internal` / `pyl_inst_materialize`（`dict_set_str_internal`，目标为新建表），不会执行用户代码；`pyl_throw` 为 A。
4. **编译期常量折叠**（`Codegen::fold_const`）经 `pyl_arith` / `pyl_cmp`，但操作数均为字面量，整个 `src/compiler` 除 `pyl_deserialize`（经 `dict_del`）外为 A。
5. **GC 期间的 free 钩子**：`gc_free_adapter` / `gc_free_payload` / `gc_free_instance` 会调用 native 对象的 `user_free`、插件对象的 `hooks->free`、实例扩展的 `host_free`，归入 U；但标记 / 清扫本体（`gc_mark_*`、`gc_trav_*`、`ImmixSpace::sweep` 之外的大多数）为 A，且其中 256 个引擎函数**只在回收期间执行**（△）。
6. **阻塞等待会轮询 GC**：`thread_shared` 的 `ts_q_wait` / `ts_park_wait` 在等待循环中调用 `pyl_gc_poll`，因此 `ts_sync.cpp` / `ts_queue.cpp` 中的 `m_ts_sync_*_acquire`、`m_ts_*` 等为 U，而不是“阻塞即安全”。
7. **插件 API 的 `x_getattr` / `x_getitem` / `x_getiter` / `x_len` 等是条件重入**（经 `prot_call` → `pyl_getattr` 等闸门），而 `x_pcall` / `x_pcall_native` / `x_pcall_kw` / `x_import_module` / `x_new_exception_type` 等为 U。
8. **`x_green_yield` 只置 `green_due` 标志**（`loadlib_api_v13.cpp:707`），真正的切换发生在后续 VM 安全点，因此为 A；`pyl_green_safepoint_tick` 同理。

### 6.4 `_internal` 切换后的调用方复核

- 直接/间接调用 `dict_*_str_internal` 族的函数（IR 级）共 2449 个：其中 **1555 个为 A**（含整个切换过程由 C→A 的 251 个；最后 10 处调用点改为 `_internal` 未改变任何函数判定），其余 600 个仍 C、294 个仍 U。
- 仍为 C/U 的原因与 `dict_*_str` 无关，属于各自独立的重入路径：用户可执行 dunder 钩子（`pyl_getattr`/`pyl_iternext`/`pyl_truthy`/`pyl_strvalue`/`pyl_cmp`/`pyl_eq`/`pyl_arith` 等）、
  真正的 GC 点（`pyl_gc_poll`/`gc_*`）、纤程切换（`swapcontext`）、脚本执行点（`pyl_call`/`pyl_pcall`/`pylV_execute`）或用户可调用对象。
- 其中首个闸门为通用 `dict_get` / `dict_set` / `dict_del` / `dict_find_index` / `dict_add_if_absent`（或其 `_slow`）的剩余 C 函数（IR 级 249 个）按原因分三类：
  1. **键非 str 的 VM 内部表**，无法用 str 专用变体：`decimal.cpp`/`decimal_mod.cpp` 的 ctx `flags`/`traps`（键是异常类对象）；
     `monitoring.cpp` 的 `frame_cache`/`code_cache`（键是整数帧号 / 原型指针）；`stdlib_math.cpp rd_sample`（整数下标临时表）。
     若要继续改成不重入，需要新增面向非 str 内部键的非重入变体（如 identity/int 键探测），当前不存在。
  2. **用户字典语义**，必须保持通用路径：`collections_native.cpp`（defaultdict）、`methods_map_set.cpp`（dict/set 方法）、
     `obj_compare.cpp`（`pyl_eq`/`pyl_dictview_as_set`）、`obj_containers.cpp`（`set_add`/`set_has`）、`vm_arith.cpp inplace_dict_ior`、
     `serialize.cpp` 反序列化重建、`vm_prim_ctor.cpp dict_fill_zip_fast`、`rt_class.cpp n_merge`、`fiber_core.cpp nf_local_*`（fiber locals 任意键）、
     `cachestore_mod.cpp`（缓存键任意）、`loadlib_api_*` / `pylua_api.*`（插件/宿主传入的字典）、`obj_dict.cpp` 公开变体自身。
  3. **键来自模块全局遍历**（可能是任意名称/非 str）：`src/core/channel.cpp n_mod_classes`、`src/runtime/executor_mod.cpp ex_mod_classes`。
- 因此这 249 个函数**不能**仅靠 `dict_*_str_internal` 改成不重入；其余 C/U 判定源自真实的用户钩子或 GC 点，不应改动。

## 附录 A：间接调用点裁决汇总

| 类别 | 数量 | 处理 |
|---|---|---|
| 内部函数（含 `std::function` / 模板回调、高阶遍历器回调） | 137 | 解析为具体目标，进入调用图 |
| `vm.alloc_fn` 宿主分配器 | 58 | 按契约不重入，标记 ◇ |
| 脚本 / native / 插件 / 宿主执行点 | 38 | 作为重入原语 P |
| 第三方库释放函数（miniz / yyjson / libmpdec `mpd_free` 等） | 12 | 纯 C 释放，不重入 |
| JIT 生成代码入口（`pyl_jit_exec` → `pj->code`） | 2 | 重入原语 P |
| 宿主 `std::function`（`pylua::Engine::guarded_env`） | 1 | 重入原语 P |
| 无目标（`blocking_job_run` / `sync_job_run` 的 `req->fn(req->ud)`、`EventDataDeleter` 等不接 VM 的线程体） | 5 | 不重入 |

## 附录 B：条件重入函数的闸门路径

| 文件 | 函数 | 到闸门的路径 |
|---|---|---|
| `src/compiler/serial.cpp` | `pyl_deserialize` | `pyl::pyl_land_recover` → `pyl::mon_frame_pop` → `pyl::dict_del` |
| `src/core/channel.cpp` | `n_mod_classes` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/channel.cpp` | `n_recv_ser` | `pyl::pyl_ser_loads_buf` → `pyl::ser_decode` → `pyl::` |
| `src/core/channel.cpp` | `n_result_ser` | `pyl::pyl_ser_loads_buf` → `pyl::ser_decode` → `pyl::` |
| `src/core/channel.cpp` | `n_send` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/core/channel.cpp` | `n_watch_ser` | `pyl::pyl_ser_loads_buf` → `pyl::ser_decode` → `pyl::` |
| `src/core/channel.cpp` | `worker_str` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/core/decimal.cpp` | `dec_abs` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_arith` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_cmp_values` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_construct` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_ctx_after_register` | `pyl::dec_ctx_build_sets` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/decimal.cpp` | `dec_ctx_alloc` | `pyl::dec_ctx_build_sets` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/decimal.cpp` | `dec_ctx_build_sets` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/decimal.cpp` | `dec_ctx_current` | `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` → `pyl::dict_set` |
| `src/core/decimal.cpp` | `dec_ctx_default_traps` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/decimal.cpp` | `dec_ctx_new_value` | `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` → `pyl::dict_set` |
| `src/core/decimal.cpp` | `dec_divmod` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_eq_values` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_from_cstr_exact` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_from_double_exact` | `pyl::dec_from_cstr_exact` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/core/decimal.cpp` | `dec_from_int_exact` | `pyl::dec_from_cstr_exact` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/core/decimal.cpp` | `dec_hash` | `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/core/decimal.cpp` | `dec_operand_or_null` | `pyl::dec_from_int_exact` → `pyl::dec_from_cstr_exact` → `pyl::dec_signal_check` |
| `src/core/decimal.cpp` | `dec_raise` | `pyl::pyl_call` |
| `src/core/decimal.cpp` | `dec_sci_str_ctx` | `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` |
| `src/core/decimal.cpp` | `dec_signal_check` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/decimal.cpp` | `dec_to_repr` | `pyl::dec_to_str` → `pyl::dec_sci_str_ctx[abi:cxx11]` → `pyl::dec_ctx_current` |
| `src/core/decimal.cpp` | `dec_to_str` | `pyl::dec_sci_str_ctx[abi:cxx11]` → `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` |
| `src/core/decimal.cpp` | `dec_unary` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/gc_finalize.cpp` | `gc_free_coroutine` | `pyl::mon_frame_pop_dead` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/obj_attr_get.cpp` | `call_annotate` | `pyl::pyl_call` |
| `src/core/obj_attr_get.cpp` | `func_annotations` | `pyl::call_annotate` → `pyl::pyl_call` |
| `src/core/obj_attr_get.cpp` | `module_annotations` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/core/obj_attr_get.cpp` | `pyl_code_from_proto` | `pyl::pyl_call` |
| `src/core/obj_attr_get.cpp` | `pyl_getattr` | `pyl::pyl_getattr_impl` → `pyl::pyl_getattr` |
| `src/core/obj_attr_get.cpp` | `pyl_getattr_default` | `pyl::pyl_getattr_impl` → `pyl::pyl_getattr` |
| `src/core/obj_attr_get.cpp` | `pyl_getattr_impl` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/core/obj_attr_get.cpp` | `pyl_trygetitem` | `pyl::pyl_ext_hook_getitem` |
| `src/core/obj_attr_get.cpp` | `type_annotations` | `pyl::call_annotate` → `pyl::pyl_call` |
| `src/core/obj_attr_get.cpp` | `type_getattr_default` | `pyl::descr_class_get` → `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_get.cpp` | `type_getattr_default_cb` | `pyl::type_getattr_default` → `pyl::descr_class_get` → `pyl::descr_get_call` |
| `src/core/obj_attr_get.cpp` | `type_getattr_default_protected` | `pyl::type_getattr_default_cb` → `pyl::type_getattr_default` → `pyl::descr_class_get` |
| `src/core/obj_attr_get.cpp` | `type_getset_attr` | `pyl::type_annotations` → `pyl::call_annotate` → `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `builtin_clsdict_resolve` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `descr_class_get` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `descr_del_call` | `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `descr_del_call_fn` | `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `descr_field_get` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/obj_attr_lookup.cpp` | `descr_get_call` | `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `descr_set_call` | `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `meta_data_descr_get` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `pyl_descr_set_call_fn` | `pyl::pyl_call` |
| `src/core/obj_attr_lookup.cpp` | `pyl_lookup_special` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_lookup.cpp` | `super_getattr<…>` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_mut.cpp` | `bind_setattro_hook` | `pyl::descr_get_call` → `pyl::pyl_pcall` |
| `src/core/obj_attr_mut.cpp` | `pyl_delattr` | `pyl::pyl_ext_hook_delattr` |
| `src/core/obj_attr_mut.cpp` | `pyl_inst_delattr_generic` | `pyl::descr_del_call` → `pyl::pyl_call` |
| `src/core/obj_attr_mut.cpp` | `pyl_inst_setattr_generic` | `pyl::descr_set_call` → `pyl::pyl_call` |
| `src/core/obj_attr_mut.cpp` | `pyl_setattr` | `pyl::pyl_ext_hook_setattr` |
| `src/core/obj_compare.cpp` | `cmpkey_order` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/core/obj_compare.cpp` | `pyl_cmp` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_compare.cpp` | `pyl_dictview_as_set` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/obj_compare.cpp` | `pyl_hash` | `pyl::pyl_ext_hook_hash` |
| `src/core/obj_compare.cpp` | `pyl_ne` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/obj_compare.cpp` | `pyl_set_subset` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/obj_containers.cpp` | `set_add` | `pyl::dict_add_if_absent` → `pyl::dict_add_if_absent_slow` |
| `src/core/obj_containers.cpp` | `set_has` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/obj_dict.cpp` | `dict_add_if_absent` | `pyl::dict_add_if_absent_slow` → `pyl::pyl_eq` |
| `src/core/obj_dict.cpp` | `dict_add_if_absent_slow<…>` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_del` | `pyl::dict_del_slow` → `pyl::pyl_eq` |
| `src/core/obj_dict.cpp` | `dict_del_int_no_rehash` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_del_slow<…>` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_del_str` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/core/obj_dict.cpp` | `dict_find_index` | `pyl::dict_find_index_slow` → `pyl::pyl_eq` |
| `src/core/obj_dict.cpp` | `dict_find_index_slow<…>` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_find_index_str` | `pyl::dict_find_index` → `pyl::dict_find_index_slow` |
| `src/core/obj_dict.cpp` | `dict_get` | `pyl::dict_get_slow` → `pyl::pyl_eq` |
| `src/core/obj_dict.cpp` | `dict_get_slow<…>` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_get_str` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/core/obj_dict.cpp` | `dict_merge_plain` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_set` | `pyl::dict_set_slow` → `pyl::pyl_eq` |
| `src/core/obj_dict.cpp` | `dict_set_slow<…>` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_dict.cpp` | `dict_set_str` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/obj_dict.cpp` | `set_add_str` | `pyl::dict_add_if_absent` → `pyl::dict_add_if_absent_slow` |
| `src/core/obj_iter.cpp` | `iternext_status` | `pyl::pyl_resume` |
| `src/core/obj_iter.cpp` | `pyl_cmp` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/core/obj_iter.cpp` | `pyl_contains` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/obj_iter.cpp` | `pyl_eq` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_iter.cpp` | `pyl_getattr` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/core/obj_iter.cpp` | `pyl_getitem` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/core/obj_iter.cpp` | `pyl_getiter` | `pyl::pyl_ext_hook_iter` |
| `src/core/obj_iter.cpp` | `pyl_iternext` | `pyl::iternext_status` → `pyl::pyl_resume` |
| `src/core/obj_iter.cpp` | `pyl_len` | `pyl::pyl_ext_hook_len` |
| `src/core/obj_iter.cpp` | `pyl_ne` | `pyl::pyl_ne` → `pyl::pyl_truthy` |
| `src/core/obj_iter.cpp` | `pyl_truthy` | `pyl::pyl_ext_hook_len` |
| `src/core/obj_iter.cpp` | `pyl_trygetattr` | `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/core/obj_iter.cpp` | `pyl_trygetitem` | `pyl::pyl_trygetitem` → `pyl::pyl_ext_hook_getitem` |
| `src/core/obj_memview.cpp` | `mv_eq_buffer` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_memview.cpp` | `mv_eq_impl` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/core/obj_memview.cpp` | `mv_pack_one` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/obj_memview.cpp` | `mv_setitem_pack` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/obj_memview.cpp` | `pyl_new_memview` | `pyl::pyl_ext_hook_buffer` |
| `src/core/obj_slice.cpp` | `bytearray_assign_slice<…>` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/core/obj_slice.cpp` | `list_assign_slice` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/core/obj_subscript.cpp` | `arr_assign_slice_impl` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/core/obj_subscript.cpp` | `pyl_delitem` | `pyl::pyl_ext_hook_delitem` |
| `src/core/obj_subscript.cpp` | `pyl_getitem` | `pyl::pyl_ext_hook_getitem` |
| `src/core/obj_subscript.cpp` | `pyl_setitem` | `pyl::pyl_ext_hook_setitem` |
| `src/core/repr.cpp` | `pyl_repr` | `pyl::repr_impl` → `pyl::pyl_ext_hook_repr` |
| `src/core/repr.cpp` | `pyl_strvalue` | `pyl::pyl_ext_hook_str` |
| `src/core/repr.cpp` | `repr_impl` | `pyl::pyl_ext_hook_repr` |
| `src/core/serialize.cpp` | `pyl_ser_loads` | `pyl::ser_decode` → `pyl::` → `pyl::dict_set` |
| `src/core/serialize.cpp` | `pyl_ser_loads_buf` | `pyl::ser_decode` → `pyl::` → `pyl::dict_set` |
| `src/core/serialize.cpp` | `ser_decode` | `pyl::` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/serialize.cpp` | `SerDec::dec` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/core/serialize.cpp` | `SerDec::make_instance` | `pyl::pyl_call` |
| `src/core/strconv.cpp` | `format_value` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/core/strconv.cpp` | `str_percent_format<…>` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/core/ts_buffer_array.cpp` | `m_ts_arr_store` | `pyl::mv_pack_one` → `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/ts_buffer_array.cpp` | `m_ts_view` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/core/ts_map.cpp` | `m_ts_map_get` | `pyl::pyl_thread_shared_map_get` → `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/core/ts_map.cpp` | `m_ts_map_get_str` | `pyl::pyl_thread_shared_map_get` → `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/core/ts_map.cpp` | `pyl_thread_shared_map_get` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/host/detail/pylua_conv.h` | `Conv<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>::from` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/host/pylua_api.cpp` | `Engine::env` | `auto pylua::Engine::host_guard_call<pylua::Engine::env` → `pylua::Engine::HostLandGuard::recover` → `pyl::pyl_land_recover` |
| `src/host/pylua_api.cpp` | `Engine::exc_text` | `bool pylua::Engine::guarded_from<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>` → `pylua::Conv<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>::from` → `pyl::pyl_strvalue` |
| `src/host/pylua_api.cpp` | `Engine::global_of` | `auto pylua::Engine::host_guard_call<pylua::Engine::global_of` → `pylua::Engine::HostLandGuard::recover` → `pyl::pyl_land_recover` |
| `src/host/pylua_api.cpp` | `Engine::held` | `auto pylua::Engine::host_guard_call<pylua::Engine::held` → `pylua::Engine::held` → `pyl::dict_get` |
| `src/host/pylua_api.cpp` | `Engine::hold` | `auto pylua::Engine::host_guard_call<pylua::Engine::hold` → `pylua::Engine::hold` → `pyl::dict_set` |
| `src/host/pylua_api.cpp` | `Engine::land_foreign` | `pyl::pyl_land_recover` → `pyl::mon_frame_pop` → `pyl::dict_del` |
| `src/host/pylua_api.cpp` | `Engine::release` | `auto pylua::Engine::host_guard_call<pylua::Engine::release` → `pylua::Engine::release` → `pyl::dict_del` |
| `src/host/pylua_api.cpp` | `Engine::set_error_from_exc` | `pylua::Engine::exc_text[abi:cxx11]` → `bool pylua::Engine::guarded_from<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>` → `pylua::Conv<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>::from` |
| `src/host/pylua_api.h` | `Engine::guarded_from` | `pylua::Conv<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char>>>::from` → `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/host/pylua_api.h` | `Engine::host_guard_call` | `pylua::Engine::HostLandGuard::recover` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/host/pylua_api.h` | `Engine::HostLandGuard::recover` | `pyl::pyl_land_recover` → `pyl::mon_frame_pop` → `pyl::dict_del` |
| `src/host/pylua_api.h` | `Engine::HostLandGuard::recover_foreign` | `pylua::Engine::land_foreign` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/pyl_roots.h` | `IterGuard::IterGuard` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/pyl_roots.h` | `IterGuard::next` | `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/array_mod.cpp` | `arr_elem_eq` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/array_mod.cpp` | `arr_eq` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/array_mod.cpp` | `arr_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/array_mod.cpp` | `arr_type_construct` | `pyl::` → `pyl::IterGuard::next` → `pyl::pyl_iternext` |
| `src/runtime/array_mod.cpp` | `array_ctor` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/array_mod.cpp` | `m_arr_count<…>` | `pyl::arr_elem_eq` → `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/array_mod.cpp` | `m_arr_extend<…>` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/array_mod.cpp` | `m_arr_fromlist<…>` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/array_mod.cpp` | `m_arr_index<…>` | `pyl::arr_elem_eq` → `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/array_mod.cpp` | `m_arr_remove<…>` | `pyl::arr_elem_eq` → `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/cachestore_mod.cpp` | `cs_drop_node` | `pyl::` → `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/cachestore_mod.cpp` | `cs_evict` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/cachestore_mod.cpp` | `cs_get` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/cachestore_mod.cpp` | `cs_map_del_node` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/cachestore_mod.cpp` | `cs_put` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/collections_native.cpp` | `dd_raise_key` | `pyl::pyl_call` |
| `src/runtime/collections_native.cpp` | `dd_update_dict` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `dd_update_kw` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `dd_update_mapping` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `deque_find` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/collections_native.cpp` | `m_dd_copy` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `m_dd_get` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/collections_native.cpp` | `m_dd_missing` | `pyl::pyl_defaultdict_missing` → `pyl::dict_set` |
| `src/runtime/collections_native.cpp` | `m_dd_pop` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/collections_native.cpp` | `m_dd_popitem` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/collections_native.cpp` | `m_dd_setdefault` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/collections_native.cpp` | `m_dd_update` | `pyl::dd_update_kw` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `m_deque_count` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/collections_native.cpp` | `m_deque_extend` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/collections_native.cpp` | `m_deque_extendleft` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/collections_native.cpp` | `m_deque_index` | `pyl::deque_find` → `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/collections_native.cpp` | `m_deque_remove` | `pyl::deque_find` → `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/collections_native.cpp` | `pyl_dd_construct` | `pyl::pyl_defaultdict_init_args` → `pyl::dd_update_kw` → `pyl::dict_set` |
| `src/runtime/collections_native.cpp` | `pyl_defaultdict_getitem` | `pyl::pyl_defaultdict_missing` → `pyl::dict_set` |
| `src/runtime/collections_native.cpp` | `pyl_defaultdict_init_args` | `pyl::dd_update_kw` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `pyl_defaultdict_missing` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/collections_native.cpp` | `pyl_defaultdict_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/collections_native.cpp` | `pyl_deque_new` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/collections_native.cpp` | `pyl_deque_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/datetime_core.cpp` | `dt_iso_format` | `pyl::tz_call_utcoffset` → `pyl::pyl_getattr` |
| `src/runtime/datetime_core.cpp` | `dt_offset_us` | `pyl::tz_call_utcoffset` → `pyl::pyl_getattr` |
| `src/runtime/datetime_core.cpp` | `dt_total_us` | `pyl::dt_offset_us` → `pyl::tz_call_utcoffset` → `pyl::pyl_getattr` |
| `src/runtime/datetime_core.cpp` | `m_dt_fromisoformat` | `pyl::parse_iso_dt` → `pyl::make_timezone_offset` → `pyl::pyl_call` |
| `src/runtime/datetime_core.cpp` | `m_dt_isoformat` | `pyl::dt_iso_format` → `pyl::tz_call_utcoffset` → `pyl::pyl_getattr` |
| `src/runtime/datetime_core.cpp` | `make_timezone_offset` | `pyl::pyl_call` |
| `src/runtime/datetime_core.cpp` | `n_adopt_type` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/datetime_core.cpp` | `n_dt_add` | `pyl::pyl_datetime_arith` → `pyl::dt_total_us` → `pyl::dt_offset_us` |
| `src/runtime/datetime_core.cpp` | `n_dt_sub` | `pyl::pyl_datetime_arith` → `pyl::dt_total_us` → `pyl::dt_offset_us` |
| `src/runtime/datetime_core.cpp` | `parse_iso_dt` | `pyl::make_timezone_offset` → `pyl::pyl_call` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_arith` | `pyl::dt_total_us` → `pyl::dt_offset_us` → `pyl::tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_cmp` | `pyl::dt_total_us` → `pyl::dt_offset_us` → `pyl::tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_eq` | `pyl::dt_total_us` → `pyl::dt_offset_us` → `pyl::tz_call_utcoffset` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_hash` | `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/datetime_core.cpp` | `pyl_datetime_str` | `pyl::dt_iso_format` → `pyl::tz_call_utcoffset` → `pyl::pyl_getattr` |
| `src/runtime/datetime_core.cpp` | `tz_call_utcoffset` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/decimal_mod.cpp` | `dec_ctx_construct` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/decimal_mod.cpp` | `dec_round_builtin` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_abs` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_add` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_divide` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_divideint` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_exp` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_ln` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_log10` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_logb` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_logical_and` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_logical_or` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_logical_xor` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_max` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_max_mag` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_min` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_min_mag` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_minus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_multiply` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_next_minus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_next_plus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_next_toward` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_normalize` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_plus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_quantize` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_remainder` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_remainder_near` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_rotate` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_scaleb` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_shift` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_sqrt` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_subtract` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_to_integral` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_to_integral_exact` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_c_to_integral_value` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_ceil` | `pyl::` → `pyl::` → `pyl::dec_signal_check` |
| `src/runtime/decimal_mod.cpp` | `cm_ceilfloor` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_copy` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/decimal_mod.cpp` | `cm_create_decimal` | `pyl::dec_construct` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_create_decimal_from_float` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_divmod` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `cm_floor` | `pyl::` → `pyl::` → `pyl::dec_signal_check` |
| `src/runtime/decimal_mod.cpp` | `cm_fma` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_number_class` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `cm_power` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `cm_same_quantum` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `cm_to_eng_string` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `cm_to_sci_string` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `dm_apply` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_compare` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `dm_compare_signal` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `dm_compare_total` | `pyl::` → `pyl::` → `pyl::dec_operand_or_null` |
| `src/runtime/decimal_mod.cpp` | `dm_compare_total_impl` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `dm_compare_total_mag` | `pyl::` → `pyl::` → `pyl::dec_operand_or_null` |
| `src/runtime/decimal_mod.cpp` | `dm_conjugate` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_copy` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_copy_abs` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_copy_negate` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_copy_sign` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_exp` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_finish` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `dm_fma` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_from_float` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `dm_is_subnormal` | `pyl::` → `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` |
| `src/runtime/decimal_mod.cpp` | `dm_ln` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_log10` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_logb` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_logical_and` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_logical_invert` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_logical_or` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_logical_xor` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_max` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_max_mag` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_min` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_min_mag` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_minus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_next_minus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_next_plus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_next_toward` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_normalize` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_number_class` | `pyl::` → `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` |
| `src/runtime/decimal_mod.cpp` | `dm_ops` | `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` → `pyl::dec_from_cstr_exact` |
| `src/runtime/decimal_mod.cpp` | `dm_plus` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_quantize` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_remainder_near` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_rotate` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_same_quantum` | `pyl::` → `pyl::dec_operand_or_null` → `pyl::dec_from_int_exact` |
| `src/runtime/decimal_mod.cpp` | `dm_scaleb` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_shift` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_sqrt` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_to_eng_string` | `pyl::` → `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` |
| `src/runtime/decimal_mod.cpp` | `dm_to_integral` | `pyl::` → `pyl::` → `pyl::dec_signal_check` |
| `src/runtime/decimal_mod.cpp` | `dm_to_integral_exact` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `dm_to_integral_value` | `pyl::` → `pyl::dec_signal_check` → `pyl::dict_get` |
| `src/runtime/decimal_mod.cpp` | `mf_copy_context` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/decimal_mod.cpp` | `mf_fmt` | `pyl::dec_signal_check` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/decimal_mod.cpp` | `mf_getcontext` | `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` |
| `src/runtime/decimal_mod.cpp` | `mf_getdefaultcontext` | `pyl::dec_ctx_new_value` → `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` |
| `src/runtime/decimal_mod.cpp` | `mf_use_exceptions` | `pyl::dec_ctx_after_register` → `pyl::dec_ctx_build_sets` → `pyl::dict_set` |
| `src/runtime/decimal_mod.cpp` | `opt_ctx` | `pyl::dec_ctx_current` → `pyl::dec_ctx_alloc` → `pyl::dec_ctx_build_sets` |
| `src/runtime/executor_mod.cpp` | `ex_mod_classes` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/fiber_core.cpp` | `nf_local_delete` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/fiber_core.cpp` | `nf_local_get` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/fiber_core.cpp` | `nf_local_set` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/functools_native.cpp` | `pyl_partial_new` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/functools_native.cpp` | `pyl_partial_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/handles.cpp` | `abi_handle_identity` | `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/runtime/io_native.cpp` | `m_bio_writelines` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/io_native.cpp` | `m_sio_writelines` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `itertools_natiter_next` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `materialize` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_accumulate` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_chain_from_iterable` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_combinations` | `pyl::` → `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_combinations_r` | `pyl::` → `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_islice<…>` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_pairwise` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_permutations` | `pyl::` → `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_product` | `pyl::` → `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/itertools_mod.cpp` | `n_starmap` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/loadlib_api_core.cpp` | `t_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/loadlib_api_core.cpp` | `x_dict_set` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/loadlib_api_core.cpp` | `x_find_global` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_core.cpp` | `x_getattr` | `pyl::t_getattr` → `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/loadlib_api_core.cpp` | `x_getitem` | `pyl::t_getitem` → `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/loadlib_api_core.cpp` | `x_getiter` | `pyl::t_getiter` → `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/loadlib_api_core.cpp` | `x_handle_identity` | `pyl::abi_handle_identity` → `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/runtime/loadlib_api_core.cpp` | `x_iternext` | `pyl::t_iternext` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/loadlib_api_core.cpp` | `x_kwarg` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_core.cpp` | `x_kwargs` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/loadlib_api_core.cpp` | `x_len` | `pyl::pyl_len` → `pyl::pyl_ext_hook_len` |
| `src/runtime/loadlib_api_core.cpp` | `x_module_set` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_core.cpp` | `x_new_set` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/loadlib_api_core.cpp` | `x_repr_value` | `pyl::t_repr` → `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/loadlib_api_core.cpp` | `x_setattr` | `pyl::t_setattr` → `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/runtime/loadlib_api_core.cpp` | `x_setitem` | `pyl::t_setitem` → `pyl::pyl_setitem` → `pyl::pyl_ext_hook_setitem` |
| `src/runtime/loadlib_api_core.cpp` | `x_truth` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/loadlib_api_v13.cpp` | `t_str` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/loadlib_api_v13.cpp` | `x_buffer_info` | `pyl::pyl_ext_hook_buffer` |
| `src/runtime/loadlib_api_v13.cpp` | `x_callable` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_v13.cpp` | `x_compare` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `x_delattr` | `pyl::pyl_delattr` → `pyl::pyl_ext_hook_delattr` |
| `src/runtime/loadlib_api_v13.cpp` | `x_delitem` | `pyl::pyl_delitem` → `pyl::pyl_ext_hook_delitem` |
| `src/runtime/loadlib_api_v13.cpp` | `x_dict_del` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/loadlib_api_v13.cpp` | `x_dict_get` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/loadlib_api_v13.cpp` | `x_dict_get_cstr` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_v13.cpp` | `x_equal` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/loadlib_api_v13.cpp` | `x_hash` | `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/runtime/loadlib_api_v13.cpp` | `x_raise_from` | `pyl::AbiSlotGuard::land` → `pyl::pyl_land_recover` → `pyl::mon_frame_pop` |
| `src/runtime/loadlib_api_v13.cpp` | `x_str_value` | `pyl::t_str` → `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/loadlib_internal.h` | `AbiSlotGuard::land` | `pyl::pyl_land_recover` → `pyl::mon_frame_pop` → `pyl::dict_del` |
| `src/runtime/loadlib_trampoline.cpp` | `t_getattr` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/loadlib_trampoline.cpp` | `t_getitem` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/loadlib_trampoline.cpp` | `t_getiter` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/loadlib_trampoline.cpp` | `t_iternext` | `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/loadlib_trampoline.cpp` | `t_len` | `pyl::pyl_len` → `pyl::pyl_ext_hook_len` |
| `src/runtime/loadlib_trampoline.cpp` | `t_setattr` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/runtime/loadlib_trampoline.cpp` | `t_setitem` | `pyl::pyl_setitem` → `pyl::pyl_ext_hook_setitem` |
| `src/runtime/loadlib_trampoline.cpp` | `t_truth` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/lru_mod.cpp` | `n_lru_make` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/methods_bytes.cpp` | `m_bl_join<…>` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/methods_bytes.cpp` | `m_bl_splitlines` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/methods_file.cpp` | `m_file_write` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/methods_file.cpp` | `m_file_writelines` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/methods_map_set.cpp` | `coerce_setarg` | `pyl::set_absorb` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `m_dict_copy` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `m_dict_get` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_dict_pop` | `pyl::dict_find_index` → `pyl::dict_find_index_slow` |
| `src/runtime/methods_map_set.cpp` | `m_dict_setdefault` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_dict_update<…>` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `m_mp_copy` | `pyl::mp_forward` → `pyl::m_dict_get` → `pyl::dict_get` |
| `src/runtime/methods_map_set.cpp` | `m_mp_get` | `pyl::mp_forward` → `pyl::m_dict_get` → `pyl::dict_get` |
| `src/runtime/methods_map_set.cpp` | `m_mp_items` | `pyl::mp_forward` → `pyl::m_dict_get` → `pyl::dict_get` |
| `src/runtime/methods_map_set.cpp` | `m_mp_keys` | `pyl::mp_forward` → `pyl::m_dict_get` → `pyl::dict_get` |
| `src/runtime/methods_map_set.cpp` | `m_mp_values` | `pyl::mp_forward` → `pyl::m_dict_get` → `pyl::dict_get` |
| `src/runtime/methods_map_set.cpp` | `m_set_add` | `pyl::set_add` → `pyl::dict_add_if_absent` |
| `src/runtime/methods_map_set.cpp` | `m_set_copy` | `pyl::set_copy_of` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_difference` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_difference_update` | `pyl::set_drop_update` → `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_discard` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_intersection` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_intersection_update` | `pyl::set_drop_update` → `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_isdisjoint` | `pyl::set_all_in` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_issubset` | `pyl::set_all_in` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_issuperset` | `pyl::set_all_in` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_remove` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_symdiff` | `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/runtime/methods_map_set.cpp` | `m_set_symdiff_update` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_union` | `pyl::set_absorb` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `m_set_update` | `pyl::set_absorb` → `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `mp_forward` | `pyl::m_dict_get` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `set_absorb` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `set_all_in` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_map_set.cpp` | `set_copy_of` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_map_set.cpp` | `set_drop_update` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/methods_memview.cpp` | `m_mv_count` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_eq` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_getitem` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_iter` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_len` | `pyl::pyl_len` → `pyl::pyl_ext_hook_len` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_ne` | `pyl::pyl_ne` → `pyl::pyl_truthy` |
| `src/runtime/methods_memview.cpp` | `m_mv_dunder_setitem` | `pyl::pyl_setitem` → `pyl::pyl_ext_hook_setitem` |
| `src/runtime/methods_memview.cpp` | `m_mv_index` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_misc.cpp` | `m_ba_extend` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/methods_misc.cpp` | `m_dict_fromkeys` | `pyl::pyl_setitem` → `pyl::pyl_ext_hook_setitem` |
| `src/runtime/methods_misc.cpp` | `m_int_from_bytes<…>` | `pyl::pyl_call` |
| `src/runtime/methods_misc.cpp` | `m_str_maketrans<…>` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/methods_misc.cpp` | `m_str_translate` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/methods_misc.cpp` | `payload_init_fill` | `pyl::pyl_call_kw` |
| `src/runtime/methods_misc.cpp` | `payload_new` | `pyl::pyl_call` |
| `src/runtime/methods_misc.cpp` | `slot_forward<…>` | `pyl::pyl_delitem` → `pyl::pyl_ext_hook_delitem` |
| `src/runtime/methods_seq.cpp` | `m_dv_isdisjoint` | `pyl::pyl_contains` → `pyl::pyl_truthy` |
| `src/runtime/methods_seq.cpp` | `m_list_count` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_seq.cpp` | `m_list_extend` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/methods_seq.cpp` | `m_list_index` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_seq.cpp` | `m_list_remove` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_seq.cpp` | `m_tuple_count` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_seq.cpp` | `m_tuple_index` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/methods_str.cpp` | `m_str_format` | `pyl::str_format_impl` → `pyl::str_format_core` → `pyl::pyl_getattr` |
| `src/runtime/methods_str.cpp` | `m_str_join` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/methods_str.cpp` | `m_str_splitlines<…>` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/methods_str.cpp` | `str_format_core` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/methods_str.cpp` | `str_format_impl` | `pyl::str_format_core` → `pyl::pyl_getattr` |
| `src/runtime/monitoring.cpp` | `mon_code_for` | `pyl::pyl_code_from_proto` → `pyl::pyl_call` |
| `src/runtime/monitoring.cpp` | `mon_frame_at_depth` | `pyl::mon_frame_for` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/monitoring.cpp` | `mon_frame_for` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/monitoring.cpp` | `mon_frame_getattr` | `pyl::mon_frame_for` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/monitoring.cpp` | `mon_frame_pop` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/monitoring.cpp` | `mon_frame_pop_dead` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/monitoring.cpp` | `mon_frame_setattr` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/monitoring.cpp` | `mon_prune_dead_frames` | `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/monitoring.cpp` | `sy_current_frames` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/monitoring.cpp` | `sy_getframe` | `pyl::mon_frame_at_depth` → `pyl::mon_frame_for` → `pyl::dict_get` |
| `src/runtime/monitoring.cpp` | `MonUnwindGuard::~MonUnwindGuard` | `pyl::mon_frame_pop` → `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/runtime/perf_heap_bisect.cpp` | `bisect_index` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `do_insort` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/perf_heap_bisect.cpp` | `n_bisect_left` | `pyl::bisect_index` → `pyl::pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `n_bisect_right` | `pyl::bisect_index` → `pyl::pyl_cmp` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heapify` | `pyl::siftup` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heapify_max` | `pyl::siftup_max` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heappop` | `pyl::siftup` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heappop_max` | `pyl::siftup_max` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heappush` | `pyl::siftdown` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heappushpop` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heapreplace` | `pyl::siftup` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_heapreplace_max` | `pyl::siftup_max` → `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `n_insort_left` | `pyl::do_insort` → `pyl::pyl_getattr` |
| `src/runtime/perf_heap_bisect.cpp` | `n_insort_right` | `pyl::do_insort` → `pyl::pyl_getattr` |
| `src/runtime/perf_heap_bisect.cpp` | `seq_get` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/perf_heap_bisect.cpp` | `seq_len` | `pyl::pyl_len` → `pyl::pyl_ext_hook_len` |
| `src/runtime/perf_heap_bisect.cpp` | `siftdown` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `siftdown_max` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `siftup` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/perf_heap_bisect.cpp` | `siftup_max` | `pyl::pyl_cmp` → `pyl::pyl_eq` |
| `src/runtime/rt_async.cpp` | `aio_connect` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/rt_async.cpp` | `aio_set_running_bi` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_async.cpp` | `sock_connect` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/rt_async.cpp` | `sock_listen` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/rt_builtins.cpp` | `cls_check_rec` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_builtins.cpp` | `meta_check_hook` | `pyl::pyl_call` |
| `src/runtime/rt_builtins.cpp` | `n_base_conv` | `pyl::pyl_call` |
| `src/runtime/rt_builtins.cpp` | `n_bin` | `pyl::n_base_conv` → `pyl::pyl_call` |
| `src/runtime/rt_builtins.cpp` | `n_filter` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_builtins.cpp` | `n_format` | `pyl::format_value` → `pyl::pyl_strvalue` |
| `src/runtime/rt_builtins.cpp` | `n_hash` | `pyl::pyl_hash` → `pyl::pyl_ext_hook_hash` |
| `src/runtime/rt_builtins.cpp` | `n_hex` | `pyl::n_base_conv` → `pyl::pyl_call` |
| `src/runtime/rt_builtins.cpp` | `n_isinstance` | `pyl::cls_check_rec` → `pyl::pyl_truthy` |
| `src/runtime/rt_builtins.cpp` | `n_len` | `pyl::pyl_len` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_builtins.cpp` | `n_map` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_builtins.cpp` | `n_oct` | `pyl::n_base_conv` → `pyl::pyl_call` |
| `src/runtime/rt_builtins.cpp` | `n_pow` | `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/runtime/rt_builtins.cpp` | `n_print<…>` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_builtins.cpp` | `n_repr` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/rt_builtins.cpp` | `pyl_create_class_call` | `pyl::n_create_class` → `pyl::create_class_impl` → `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `base_mro_entries` | `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_class.cpp` | `create_class_impl<…>` | `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `descr_fill` | `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_class.cpp` | `m_prop_deleter` | `pyl::prop_copy` → `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `m_prop_du_del` | `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `m_prop_du_get` | `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `m_prop_du_set` | `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `m_prop_getter` | `pyl::prop_copy` → `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `m_prop_setter` | `pyl::prop_copy` → `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `n_create_class` | `pyl::create_class_impl` → `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `n_delitem` | `pyl::pyl_delitem` → `pyl::pyl_ext_hook_delitem` |
| `src/runtime/rt_class.cpp` | `n_descr_init` | `pyl::descr_fill` → `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_class.cpp` | `n_descr_new` | `pyl::descr_fill` → `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_class.cpp` | `n_extend` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/rt_class.cpp` | `n_input` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/rt_class.cpp` | `n_merge` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/runtime/rt_class.cpp` | `n_pyl_nt_new` | `pyl::pyl_inst_setattr_generic` → `pyl::descr_set_call` |
| `src/runtime/rt_class.cpp` | `n_quit` | `pyl::pyl_throw_system_exit` → `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `n_type_call` | `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `n_type_getattribute` | `pyl::type_getattr_default` → `pyl::descr_class_get` → `pyl::descr_get_call` |
| `src/runtime/rt_class.cpp` | `n_type_new` | `pyl::create_class_impl` → `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `n_unpack` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/rt_class.cpp` | `n_unpack_ex` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/rt_class.cpp` | `prop_copy` | `pyl::pyl_call` |
| `src/runtime/rt_class.cpp` | `pyl_create_class_as` | `pyl::create_class_impl` → `pyl::pyl_call_kw` |
| `src/runtime/rt_class.cpp` | `pyl_descr_construct` | `pyl::descr_fill` → `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_iter_builtins.cpp` | `fast_truthy` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_iter_builtins.cpp` | `minmax_impl<…>` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_all` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_any` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_count_elements` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_enumerate<…>` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_iter` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_max` | `pyl::minmax_impl` → `pyl::pyl_getiter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_min` | `pyl::minmax_impl` → `pyl::pyl_getiter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_next` | `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/rt_iter_builtins.cpp` | `n_reversed` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/rt_iter_builtins.cpp` | `n_sum<…>` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/rt_iter_builtins.cpp` | `n_zip<…>` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_iter_builtins.cpp` | `natiter_next` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_match.cpp` | `mn_match_attr` | `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_match.cpp` | `mn_match_rest` | `pyl::pyl_eq` → `pyl::dict_get` |
| `src/runtime/rt_match.cpp` | `n_abs` | `pyl::pyl_call` |
| `src/runtime/rt_match.cpp` | `n_delattr` | `pyl::pyl_delattr` → `pyl::pyl_ext_hook_delattr` |
| `src/runtime/rt_match.cpp` | `n_divmod` | `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/runtime/rt_match.cpp` | `n_getattr` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/rt_match.cpp` | `n_hasattr` | `pyl::pyl_trygetattr` → `pyl::pyl_getattr` |
| `src/runtime/rt_match.cpp` | `n_issubclass` | `pyl::cls_check_rec` → `pyl::pyl_truthy` |
| `src/runtime/rt_match.cpp` | `n_object_delattr` | `pyl::pyl_delattr` → `pyl::pyl_ext_hook_delattr` |
| `src/runtime/rt_match.cpp` | `n_object_getattribute` | `pyl::pyl_getattr_default` → `pyl::pyl_getattr_impl` |
| `src/runtime/rt_match.cpp` | `n_object_setattr` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/runtime/rt_match.cpp` | `n_round<…>` | `pyl::pyl_call` |
| `src/runtime/rt_match.cpp` | `n_setattr` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/runtime/rt_reflect.cpp` | `n_ascii` | `pyl::pyl_repr` → `pyl::repr_impl` |
| `src/runtime/rt_reflect.cpp` | `n_assert` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/rt_reflect.cpp` | `n_vars` | `pyl::pyl_getattr` → `pyl::pyl_getattr_impl` |
| `src/runtime/stdlib_gc.cpp` | `gc_set_young_auto` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/runtime/stdlib_json.cpp` | `js_dumps<…>` | `pyl::json_to_yy` → `pyl::pyl_strvalue` |
| `src/runtime/stdlib_json.cpp` | `js_loads` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/stdlib_json.cpp` | `json_to_yy` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/stdlib_json.cpp` | `json_to_yy_iter` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/runtime/stdlib_math.cpp` | `int_u128_val` | `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/runtime/stdlib_math.cpp` | `mm_dist` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/stdlib_math.cpp` | `mm_fsum` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/stdlib_math.cpp` | `mm_lcm` | `pyl::int_u128_val` → `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/runtime/stdlib_math.cpp` | `mm_prod<…>` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/stdlib_math.cpp` | `mm_sumprod` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/runtime/stdlib_math.cpp` | `rd_choice` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/runtime/stdlib_math.cpp` | `rd_sample` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/runtime/stdlib_subprocess.cpp` | `os_stat` | `pyl::pyl_call` |
| `src/runtime/stdlib_subprocess.cpp` | `stat_result_getitem` | `pyl::pyl_getitem` → `pyl::pyl_ext_hook_getitem` |
| `src/runtime/stdlib_sys.cpp` | `rt_register_stdlib` | `pyl::set_add_str` → `pyl::dict_add_if_absent` → `pyl::dict_add_if_absent_slow` |
| `src/runtime/stdlib_sys.cpp` | `sy_exit` | `pyl::pyl_throw_system_exit` → `pyl::pyl_call` |
| `src/runtime/stdlib_sys.cpp` | `sy_getframeinfo` | `pyl::mon_frame_getattr` → `pyl::mon_frame_for` → `pyl::dict_get` |
| `src/runtime/stdlib_sys.cpp` | `sy_getframemodulename` | `pyl::mon_frame_getattr` → `pyl::mon_frame_for` → `pyl::dict_get` |
| `src/runtime/struct_mod.cpp` | `n_st_pack` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |
| `src/vm/vm_arith.cpp` | `inplace_dict_ior` | `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/vm/vm_arith.cpp` | `inplace_list_iadd` | `pyl::pyl_getiter` → `pyl::pyl_ext_hook_iter` |
| `src/vm/vm_arith.cpp` | `inplace_set_binop` | `pyl::set_add` → `pyl::dict_add_if_absent` |
| `src/vm/vm_arith.cpp` | `inplace_set_ior` | `pyl::set_add` → `pyl::dict_add_if_absent` |
| `src/vm/vm_arith.cpp` | `pyl_arith` | `pyl::pyl_datetime_arith` → `pyl::dt_total_us` → `pyl::dt_offset_us` |
| `src/vm/vm_arith.cpp` | `pyl_arith_inplace` | `pyl::pyl_call` |
| `src/vm/vm_arith.cpp` | `pyl_unary` | `pyl::pyl_call` |
| `src/vm/vm_call.cpp` | `pcall_land` | `pyl::pyl_land_recover` → `pyl::mon_frame_pop` → `pyl::dict_del` |
| `src/vm/vm_call.cpp` | `pyl_land_recover` | `pyl::mon_frame_pop` → `pyl::dict_del` → `pyl::dict_del_slow` |
| `src/vm/vm_coro.cpp` | `co_finalize_dead` | `pyl::mon_frame_pop_dead` → `pyl::dict_get` → `pyl::dict_get_slow` |
| `src/vm/vm_coro.cpp` | `pyl_print_exc` | `pyl::print_exc_safe` → `pyl::print_exc_guarded` → `pyl::print_exc_chain` |
| `src/vm/vm_exc.cpp` | `print_exc_chain` | `pyl::print_exc_line_safe` → `pyl::print_exc_line_guarded` → `pyl::pyl_strvalue` |
| `src/vm/vm_exc.cpp` | `print_exc_guarded` | `pyl::print_exc_chain` → `pyl::print_exc_line_safe` → `pyl::print_exc_line_guarded` |
| `src/vm/vm_exc.cpp` | `print_exc_line_guarded` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/vm/vm_exc.cpp` | `print_exc_line_safe` | `pyl::print_exc_line_guarded` → `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/vm/vm_exc.cpp` | `print_exc_safe` | `pyl::print_exc_guarded` → `pyl::print_exc_chain` → `pyl::print_exc_line_safe` |
| `src/vm/vm_exc.cpp` | `print_exit_code_guarded` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/vm/vm_exc.cpp` | `pyl_throw_system_exit` | `pyl::pyl_call` |
| `src/vm/vm_exc.cpp` | `system_exit_status` | `pyl::print_exit_code_guarded` → `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/vm/vm_exec_slow.cpp` | `vm_op_concat_generic` | `pyl::pyl_arith` → `pyl::pyl_datetime_arith` |
| `src/vm/vm_exec_slow.cpp` | `vm_op_concat_slow` | `pyl::pyl_strvalue` → `pyl::pyl_ext_hook_str` |
| `src/vm/vm_exec_slow.cpp` | `vm_op_setfield_gen_slow` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/vm/vm_exec_slow.cpp` | `vm_op_setfield_inst_slow` | `pyl::pyl_setattr` → `pyl::pyl_ext_hook_setattr` |
| `src/vm/vm_exec_slow.cpp` | `vm_unpack_ex` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/vm/vm_exec_slow.cpp` | `vm_unpack_sequence` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/vm/vm_prim_ctor.cpp` | `bytes_ctor` | `pyl::IterGuard::next` → `pyl::pyl_iternext` → `pyl::iternext_status` |
| `src/vm/vm_prim_ctor.cpp` | `dict_fill_zip_fast<…>` | `pyl::dict_set` → `pyl::dict_set_slow` |
| `src/vm/vm_prim_ctor.cpp` | `mv_ctor` | `pyl::pyl_new_memview` → `pyl::pyl_ext_hook_buffer` |
| `src/vm/vm_prim_ctor.cpp` | `prim_type_call` | `pyl::pyl_truthy` → `pyl::pyl_ext_hook_len` |

