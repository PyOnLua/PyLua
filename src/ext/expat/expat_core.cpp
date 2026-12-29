// expat_core.cpp — 外置 pyexpat.pil：expat 2.x 封装（xml.etree / xml.dom.minidom 底座）
//
// 设计（pylua_ext.h v4）：
//   * 插件对象只持 C 指针（XML_Parser），不持 pyl_value；脚本回调表由 .pyl 侧
//     每次 Parse 以 dict 传入，本文件把它放在插件对象自带的 ParseCtx 里交给 expat userData
//     （堆上，回调内异常越出 XML_Parse 后也不会留下悬空栈指针）。
//   * 错误以 [ok, code, line, col, byteindex, message] 列表返回；脚本 shim 抛 ExpatError。
//   * 回调里脚本抛异常：pcall 返回 err（不抛异常），置 failed + XML_StopParser，
//     Parse 返回后由脚本侧按 code=-2 报错。
//
// 资源纪律（编码规范 §1）：XML_Parser / base 缓冲 / 输入副本 / 内容模型分别由 XmlParserPtr、
// MallocPtr、ContentModelOwner 唯一持有，析构即释放；ParserObj 由 unique_ptr 持有至建盒成功
// 移交宿主（h_free 即 delete）。C 库回调的 void *ud、C 串与借用的解析器句柄保持裸指针形态。
//
// 导出：pyl_module_pyexpat（模块名 pyexpat）。

#include "expat.h"
#include "host/pylua_ext.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using pylua::MallocPtr;

// expat 解析器句柄属主：析构 XML_ParserFree（空句柄不操作；置毒路径用 reset() 即释放+置空）。
struct XmlParserFree {
    void operator()(XML_ParserStruct *p) const noexcept {
        if (p)
            XML_ParserFree(p);
    }
};
using XmlParserPtr = std::unique_ptr<XML_ParserStruct, XmlParserFree>;

typedef struct ParseCtx {
    const pyl_ApiV1 *api = nullptr; // ABI 面：当前调用的 api 表（借用）
    pyl_vm *vm = nullptr;           // ABI 面
    pyl_value handlers = PYL_NONE;
    XML_Parser parser = nullptr; // 借用所属 ParserObj 的句柄（回调期有效）
    int ordered = 0;
    int specified = 0;
    int failed = 0;
} ParseCtx;

// 解析上下文嵌在插件对象上（堆上）而非 f_parse 的栈帧：XML_Parse 在 pcall_native
// 落点内执行，userData 若指向已返回的栈帧，异常收口或下次使用解析器即 UAF。
typedef struct ParserObj {
    XmlParserPtr p;       // 解析器属主
    MallocPtr<char> base; // set_base 的 C 串副本属主（expat 内部指向它）
    ParseCtx ctx;
    int poisoned = 0; // 回调内异常越出 XML_Parse 后置位：解析器内部状态不可信，不可再用
    int in_parse = 0; // 1 = 正在 XML_Parse 内（回调里递归 Parse 会破坏 userData/解析器状态）
} ParserObj;

// expat 的 userData 回调实参 → 解析上下文（XML_SetUserData 只会写入 ParserObj::ctx 的地址）。
static ParseCtx &ctx_of(void *ud) { return *static_cast<ParseCtx *>(ud); }

static int get_handler(ParseCtx &c, const char *name, pyl_value *out) {
    int err = 0;
    const pyl_ApiV1 *api = c.api;
    pyl_vm *vm = c.vm;
    // H-22：回调参数构造或查找期间的 OOM/pending 必须停机，不能被后续 getitem/pcall 吞掉。
    if (c.failed || api->pending(vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return 0;
    }
    // dict 查找（str 键）无用户代码 / 无 GC 安全点：key 与结果都不需挂根
    pyl_value key = api->new_str(vm, name, strlen(name));
    if (api->pending(vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return 0;
    }
    pyl_value v = api->getitem(vm, c.handlers, key, &err);
    if (api->pending(vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return 0;
    }
    if (err)
        return 0;
    if (v == PYL_NONE || v == PYL_UNDEF)
        return 0;
    *out = v;
    return 1;
}

static int has_handler(ParseCtx &c, const char *name) {
    pyl_value v;
    return get_handler(c, name, &v);
}

// 回调帧水位：入口记临时句柄水位、出口释放——整次 f_parse 里每事件创建的
// name/attrs 值不再累积成根（原实现 O(事件数) 句柄直到 Parse 返回才回收）。
// CB_BEGIN 同时把 c.failed / pending 的短路前置到任何分配之前：ABI v9 槽不抛
// （OOM 只登记 pending + 返回哨兵），因此在回调体内发现 pending 也必须停机，
// 否则会把 PYL_UNDEF 当实参继续分发给脚本。
#define CB_BEGIN(c)                                                                                                    \
    uint32_t _cb_mk = (c).api->temp_mark((c).vm);                                                                     \
    if ((c).failed || (c).api->pending((c).vm)) {                                                                     \
        (c).failed = 1;                                                                                               \
        XML_StopParser((c).parser, XML_FALSE);                                                                        \
        (c).api->temp_release((c).vm, _cb_mk);                                                                        \
        return;                                                                                                       \
    }
#define CB_END(c)                                                                                                      \
    do {                                                                                                               \
        if ((c).api->pending((c).vm)) {                                                                                \
            (c).failed = 1;                                                                                            \
            XML_StopParser((c).parser, XML_FALSE);                                                                    \
        }                                                                                                              \
        (c).api->temp_release((c).vm, _cb_mk);                                                                        \
    } while (0)

static int call_handler(ParseCtx &c, const char *name, const pyl_value *args, int n) {
    pyl_value fn;
    int err = 0;
    if (c.failed)
        return 0;
    const pyl_ApiV1 *api = c.api;
    pyl_vm *vm = c.vm;
    // pcall 入口把 fn/实参压栈成根，无需逐个挂根
    int found = get_handler(c, name, &fn);
    if (api->pending(vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return 0;
    }
    if (found)
        api->pcall(vm, fn, args, n, &err);
    if (!found)
        return 0;
    if (err || api->pending(vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return 0;
    }
    return 1;
}

static pyl_value str_or_none(ParseCtx &c, const XML_Char *s) {
    if (!s)
        return PYL_NONE;
    return c.api->new_str(c.vm, s, strlen(s));
}

static pyl_value content_value(ParseCtx &c, const XML_Content *m, int depth) {
    const pyl_ApiV1 *api = c.api;
    pyl_vm *vm = c.vm;
    // DTD 内容模型可被深层嵌套的 <!ELEMENT (…(a)…)> 打爆 C 栈；expat 自身已改迭代，
    // 回调层不能重新引入递归。超限即停解析，由 f_parse 按失败返回。
    if (depth > 256) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        return PYL_NONE;
    }
    pyl_value l = api->new_list(vm);
    unsigned int i;
    pyl_value kids;
    api->list_push(vm, l, api->new_int(vm, (int)m->type));
    api->list_push(vm, l, api->new_int(vm, (int)m->quant));
    api->list_push(vm, l, m->name ? api->new_str(vm, m->name, strlen(m->name)) : PYL_NONE);
    kids = api->new_list(vm);
    for (i = 0; i < m->numchildren; i++) {
        if (c.failed || api->pending(vm))
            break;
        api->list_push(vm, kids, content_value(c, &m->children[i], depth + 1));
    }
    api->list_push(vm, l, kids);
    return l;
}

// ---------------------------------------------------------------- 回调

static void XMLCALL cb_start(void *ud, const XML_Char *name, const XML_Char **atts) {
    ParseCtx &c = ctx_of(ud);
    const pyl_ApiV1 *api = c.api;
    pyl_vm *vm = c.vm;
    pyl_value namev, attrs, args[2];
    int i, n = 0;
    CB_BEGIN(c);
    namev = api->new_str(vm, name, strlen(name));
    if (atts) {
        if (c.specified) {
            // expat 按槽位计数（偶数值 = 属性个数×2）；仅报告文档中显式出现的属性
            n = XML_GetSpecifiedAttributeCount(c.parser);
            if (n < 0)
                n = 0;
        } else {
            for (i = 0; atts[i]; i += 2)
                n++;
            n *= 2;
        }
    }
    if (c.ordered) {
        attrs = api->new_list(vm);
        for (i = 0; i < n && !api->pending(vm); i += 2) {
            pyl_value ak = api->new_str(vm, atts[i], strlen(atts[i]));
            if (api->pending(vm))
                break;
            api->list_push(vm, attrs, ak);
            if (api->pending(vm))
                break;
            pyl_value av = api->new_str(vm, atts[i + 1], strlen(atts[i + 1]));
            if (api->pending(vm))
                break;
            api->list_push(vm, attrs, av);
        }
    } else {
        attrs = api->new_dict(vm);
        for (i = 0; i < n && !api->pending(vm); i += 2) {
            pyl_value ak = api->new_str(vm, atts[i], strlen(atts[i]));
            if (api->pending(vm))
                break;
            pyl_value av = api->new_str(vm, atts[i + 1], strlen(atts[i + 1]));
            if (api->pending(vm))
                break;
            api->dict_set(vm, attrs, ak, av);
        }
    }
    if (api->pending(vm)) {
        CB_END(c);
        return;
    }
    args[0] = namev;
    args[1] = attrs;
    call_handler(c, "StartElement", args, 2);
    CB_END(c);
}

static void XMLCALL cb_end(void *ud, const XML_Char *name) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a;
    CB_BEGIN(c);
    a = c.api->new_str(c.vm, name, strlen(name));
    call_handler(c, "EndElement", &a, 1);
    CB_END(c);
}

static void XMLCALL cb_chardata(void *ud, const XML_Char *s, int len) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a;
    CB_BEGIN(c);
    a = c.api->new_str(c.vm, s, (size_t)(len < 0 ? 0 : len));
    call_handler(c, "CharacterData", &a, 1);
    CB_END(c);
}

static void XMLCALL cb_pi(void *ud, const XML_Char *target, const XML_Char *data) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[2];
    CB_BEGIN(c);
    a[0] = str_or_none(c, target);
    a[1] = str_or_none(c, data);
    call_handler(c, "ProcessingInstruction", a, 2);
    CB_END(c);
}

static void XMLCALL cb_comment(void *ud, const XML_Char *data) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a;
    CB_BEGIN(c);
    a = str_or_none(c, data);
    call_handler(c, "Comment", &a, 1);
    CB_END(c);
}

static void XMLCALL cb_start_cdata(void *ud) {
    ParseCtx &c = ctx_of(ud);
    CB_BEGIN(c);
    call_handler(c, "StartCdataSection", NULL, 0);
    CB_END(c);
}
static void XMLCALL cb_end_cdata(void *ud) {
    ParseCtx &c = ctx_of(ud);
    CB_BEGIN(c);
    call_handler(c, "EndCdataSection", NULL, 0);
    CB_END(c);
}

static void XMLCALL cb_start_ns(void *ud, const XML_Char *prefix, const XML_Char *uri) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[2];
    CB_BEGIN(c);
    a[0] = str_or_none(c, prefix);
    a[1] = str_or_none(c, uri);
    call_handler(c, "StartNamespaceDecl", a, 2);
    CB_END(c);
}
static void XMLCALL cb_end_ns(void *ud, const XML_Char *prefix) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a;
    CB_BEGIN(c);
    a = str_or_none(c, prefix);
    call_handler(c, "EndNamespaceDecl", &a, 1);
    CB_END(c);
}

static void XMLCALL cb_doctype_start(void *ud, const XML_Char *name, const XML_Char *sysid, const XML_Char *pubid,
                                     int has_internal) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[4];
    CB_BEGIN(c);
    a[0] = str_or_none(c, name);
    a[1] = str_or_none(c, sysid);
    a[2] = str_or_none(c, pubid);
    a[3] = c.api->new_int(c.vm, has_internal ? 1 : 0);
    call_handler(c, "StartDoctypeDecl", a, 4);
    CB_END(c);
}
static void XMLCALL cb_doctype_end(void *ud) {
    ParseCtx &c = ctx_of(ud);
    CB_BEGIN(c);
    call_handler(c, "EndDoctypeDecl", NULL, 0);
    CB_END(c);
}

static void XMLCALL cb_entity_decl(void *ud, const XML_Char *name, int is_param, const XML_Char *value, int value_len,
                                   const XML_Char *base, const XML_Char *sysid, const XML_Char *pubid,
                                   const XML_Char *notation) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[7];
    CB_BEGIN(c);
    a[0] = str_or_none(c, name);
    a[1] = c.api->new_int(c.vm, is_param ? 1 : 0);
    a[2] = value ? c.api->new_str(c.vm, value, (size_t)(value_len < 0 ? 0 : value_len)) : PYL_NONE;
    a[3] = str_or_none(c, base);
    a[4] = str_or_none(c, sysid);
    a[5] = str_or_none(c, pubid);
    a[6] = str_or_none(c, notation);
    call_handler(c, "EntityDecl", a, 7);
    CB_END(c);
}

static void XMLCALL cb_notation_decl(void *ud, const XML_Char *name, const XML_Char *base, const XML_Char *sysid,
                                     const XML_Char *pubid) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[4];
    CB_BEGIN(c);
    a[0] = str_or_none(c, name);
    a[1] = str_or_none(c, base);
    a[2] = str_or_none(c, sysid);
    a[3] = str_or_none(c, pubid);
    call_handler(c, "NotationDecl", a, 4);
    CB_END(c);
}

static void XMLCALL cb_xml_decl(void *ud, const XML_Char *version, const XML_Char *encoding, int standalone) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[3];
    CB_BEGIN(c);
    a[0] = str_or_none(c, version);
    a[1] = str_or_none(c, encoding);
    a[2] = c.api->new_int(c.vm, standalone);
    call_handler(c, "XmlDecl", a, 3);
    CB_END(c);
}

// ElementDecl：model 归回调所有（expat 契约：必须 XML_FreeContentModel）——无条件泄漏
// 会随 DTD 元素声明数线性增长。内容模型构造含多次分配；ABI v9 槽不抛（pending+哨兵），
// 经 pcall_native 兜住任何 C++ 异常；ContentModelOwner 在回调出口（含异常展开）释放 model。
typedef struct {
    ParseCtx &c;
    const XML_Char *name;
    XML_Content *model;
} ElemDeclReq;
static int elem_decl_cb(pyl_vm *vm, void *ud) {
    ElemDeclReq &r = *static_cast<ElemDeclReq *>(ud);
    pyl_value a[2];
    (void)vm;
    a[0] = str_or_none(r.c, r.name);
    a[1] = content_value(r.c, r.model, 0);
    call_handler(r.c, "ElementDecl", a, 2);
    return 0;
}
struct ContentModelOwner {
    XML_Parser parser;
    XML_Content *model;
    ContentModelOwner(XML_Parser parser_, XML_Content *model_) : parser(parser_), model(model_) {}
    ~ContentModelOwner() { XML_FreeContentModel(parser, model); }
    ContentModelOwner(const ContentModelOwner &) = delete;
    ContentModelOwner &operator=(const ContentModelOwner &) = delete;
};
static void XMLCALL cb_element_decl(void *ud, const XML_Char *name, XML_Content *model) {
    ParseCtx &c = ctx_of(ud);
    ContentModelOwner model_owner{c.parser, model};
    ElemDeclReq r{c, name, model};
    pyl_value e = PYL_NONE;
    uint32_t mk = c.api->temp_mark(c.vm);
    if (!c.failed && !c.api->pending(c.vm) && c.api->pcall_native(c.vm, elem_decl_cb, &r, &e)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
        if (e != PYL_NONE && e != PYL_UNDEF)
            c.api->raise_value(c.vm, e);
    }
    if (c.api->pending(c.vm)) {
        c.failed = 1;
        XML_StopParser(c.parser, XML_FALSE);
    }
    c.api->temp_release(c.vm, mk);
}

static void XMLCALL cb_attlist_decl(void *ud, const XML_Char *elname, const XML_Char *attname, const XML_Char *type,
                                    const XML_Char *dflt, int isrequired) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[5];
    CB_BEGIN(c);
    a[0] = str_or_none(c, elname);
    a[1] = str_or_none(c, attname);
    a[2] = str_or_none(c, type);
    a[3] = str_or_none(c, dflt);
    a[4] = c.api->new_int(c.vm, isrequired ? 1 : 0);
    call_handler(c, "AttlistDecl", a, 5);
    CB_END(c);
}

static void XMLCALL cb_skipped_entity(void *ud, const XML_Char *name, int is_param) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a[2];
    CB_BEGIN(c);
    a[0] = str_or_none(c, name);
    a[1] = c.api->new_int(c.vm, is_param ? 1 : 0);
    call_handler(c, "SkippedEntity", a, 2);
    CB_END(c);
}

static void XMLCALL cb_default(void *ud, const XML_Char *s, int len) {
    ParseCtx &c = ctx_of(ud);
    pyl_value a;
    CB_BEGIN(c);
    a = c.api->new_str(c.vm, s, (size_t)(len < 0 ? 0 : len));
    if (!call_handler(c, "DefaultHandlerExpand", &a, 1))
        call_handler(c, "DefaultHandler", &a, 1);
    CB_END(c);
}

static int XMLCALL cb_external_ref(XML_Parser parser, const XML_Char *context, const XML_Char *base,
                                   const XML_Char *sysid, const XML_Char *pubid) {
    // userData 由 XML_SetUserData 写入，解析器未在 f_parse 内时为 NULL（可空观察指针）
    ParseCtx *cp = static_cast<ParseCtx *>(XML_GetUserData(parser));
    pyl_value a[4], fn;
    int err = 0;
    uint32_t mk;
    int rc = XML_STATUS_OK;
    if (!cp)
        return XML_STATUS_ERROR;
    ParseCtx &c = *cp;
    mk = c.api->temp_mark(c.vm);
    if (c.failed || c.api->pending(c.vm))
        rc = XML_STATUS_ERROR;
    else if (!get_handler(c, "ExternalEntityRef", &fn))
        rc = XML_STATUS_OK;
    else {
        a[0] = str_or_none(c, context);
        a[1] = str_or_none(c, base);
        a[2] = str_or_none(c, sysid);
        a[3] = str_or_none(c, pubid);
        {
            pyl_value rv = c.api->pcall(c.vm, fn, a, 4, &err);
            if (err) {
                c.failed = 1;
                rc = XML_STATUS_ERROR;
            } else {
                int terr = 0;
                int tr = c.api->truth(c.vm, rv, &terr);
                if (terr) {
                    c.failed = 1;
                    rc = XML_STATUS_ERROR;
                } else if (!tr) {
                    // CPython pyexpat：ExternalEntityRefHandler 返回假值即中止解析
                    c.failed = 1;
                    rc = XML_STATUS_ERROR;
                }
            }
        }
    }
    if (c.api->pending(c.vm)) {
        c.failed = 1;
        rc = XML_STATUS_ERROR;
    }
    c.api->temp_release(c.vm, mk);
    return rc;
}

// ---------------------------------------------------------------- 方法

static pyl_value err_result(const pyl_ApiV1 *api, pyl_vm *vm, int code, int line, int col, int64_t byte,
                            const char *msg) {
    pyl_value l = api->new_list(vm);
    api->list_push(vm, l, api->new_int(vm, 0));
    api->list_push(vm, l, api->new_int(vm, code));
    api->list_push(vm, l, api->new_int(vm, line));
    api->list_push(vm, l, api->new_int(vm, col));
    api->list_push(vm, l, api->new_int(vm, byte));
    api->list_push(vm, l, api->new_str(vm, msg ? msg : "XML parse error", strlen(msg ? msg : "XML parse error")));
    return l;
}

// 解析器可用性：回调内异常越出 XML_Parse 后解析器内部状态不可信（见 f_parse 落点）。
// 返回借用的解析器句柄（C 库句柄）；置毒/已释放时登记 pending 并返回空。
static XML_Parser parser_live(const pyl_ApiV1 *api, pyl_vm *vm, ParserObj &po) {
    if (po.poisoned || !po.p) {
        api->raise(vm, "pyexpat: parser is no longer usable after an aborted parse");
        return nullptr;
    }
    return po.p.get();
}

// XML_Parse 的受保护执行体：回调内的异常（OOM）在本层 pcall_native 落点收口，
// 不再越过 libexpat 的 C 栈帧；落点里清理 userData/输入副本并把解析器置毒。
// （pcall_native 的 ud：字段均为借用——解析器句柄与输入副本在 f_parse 帧内由属主保活。）
typedef struct {
    XML_Parser parser;
    const char *data;
    int len;
    int isfinal;
    int rc;
} ParseWork;
static int parse_work_cb(pyl_vm *vm, void *ud) {
    ParseWork *w = static_cast<ParseWork *>(ud);
    (void)vm;
    w->rc = XML_Parse(w->parser, w->data, w->len, w->isfinal);
    return 0;
}

// 按本次 parse 的 handlers 字典注册事件：没有 handler 的事件不注册（expat 既不构造
// 参数也不回调）；ElementDecl/AttlistDecl/EntityDecl 一类注册本身还会让 expat 做额外
// 工作（内容模型构建、声明上报），按需注册一并省掉。
static void apply_handlers(XML_Parser p, ParseCtx &c) {
    uint32_t mk = c.api->temp_mark(c.vm);
    XML_SetStartElementHandler(p, has_handler(c, "StartElement") ? cb_start : NULL);
    XML_SetEndElementHandler(p, has_handler(c, "EndElement") ? cb_end : NULL);
    XML_SetCharacterDataHandler(p, has_handler(c, "CharacterData") ? cb_chardata : NULL);
    XML_SetProcessingInstructionHandler(p, has_handler(c, "ProcessingInstruction") ? cb_pi : NULL);
    XML_SetCommentHandler(p, has_handler(c, "Comment") ? cb_comment : NULL);
    XML_SetStartCdataSectionHandler(p, has_handler(c, "StartCdataSection") ? cb_start_cdata : NULL);
    XML_SetEndCdataSectionHandler(p, has_handler(c, "EndCdataSection") ? cb_end_cdata : NULL);
    XML_SetStartNamespaceDeclHandler(p, has_handler(c, "StartNamespaceDecl") ? cb_start_ns : NULL);
    XML_SetEndNamespaceDeclHandler(p, has_handler(c, "EndNamespaceDecl") ? cb_end_ns : NULL);
    XML_SetStartDoctypeDeclHandler(p, has_handler(c, "StartDoctypeDecl") ? cb_doctype_start : NULL);
    XML_SetEndDoctypeDeclHandler(p, has_handler(c, "EndDoctypeDecl") ? cb_doctype_end : NULL);
    XML_SetEntityDeclHandler(p, has_handler(c, "EntityDecl") ? cb_entity_decl : NULL);
    XML_SetNotationDeclHandler(p, has_handler(c, "NotationDecl") ? cb_notation_decl : NULL);
    XML_SetXmlDeclHandler(p, has_handler(c, "XmlDecl") ? cb_xml_decl : NULL);
    XML_SetElementDeclHandler(p, has_handler(c, "ElementDecl") ? cb_element_decl : NULL);
    XML_SetAttlistDeclHandler(p, has_handler(c, "AttlistDecl") ? cb_attlist_decl : NULL);
    XML_SetSkippedEntityHandler(p, has_handler(c, "SkippedEntity") ? cb_skipped_entity : NULL);
    XML_SetDefaultHandlerExpand(
        p, (has_handler(c, "DefaultHandlerExpand") || has_handler(c, "DefaultHandler")) ? cb_default : NULL);
    XML_SetExternalEntityRefHandler(p, has_handler(c, "ExternalEntityRef") ? cb_external_ref : NULL);
    c.api->temp_release(c.vm, mk);
}

static pyl_value f_parse(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    ParserObj &po = *static_cast<ParserObj *>(user);
    const char *data = NULL;
    MallocPtr<char> copy; // 输入副本属主：所有出口（含提前 return）自动释放
    size_t len = 0;
    int t;
    int isfinal, ordered, specified;
    int rc;
    (void)ab;
    (void)kw;
    if (nargs < 5) {
        if (nargs < 5)
            api->raise(vm, "pyexpat: parse expects (data, isfinal, handlers, ordered, specified)");
        return PYL_UNDEF;
    }
    parser_live(api, vm, po);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (po.in_parse) {
        api->raise_exception(vm, NULL, "ValueError", "cannot parse recursively");
        return PYL_UNDEF;
    }
    t = api->type(vm, api->arg(vm, 0));
    if (t == PYL_T_STR)
        data = api->str_data(vm, api->arg(vm, 0), &len);
    else if (t == PYL_T_BYTES)
        data = (const char *)api->bytes_data(vm, api->arg(vm, 0), &len);
    else {
        api->raise(vm, "pyexpat: Parse() argument must be str or bytes");
        return PYL_UNDEF; // 审计-15 H-19：缺 return 会继续解析空输入并吞掉 pending
    }
    if (!data) {
        if (len != 0) {
            if (len != 0)
                api->raise(vm, "pyexpat: bad input buffer");
            return PYL_UNDEF;
        }
        data = ""; // 空 bytearray 可能 data==NULL
    }
    if (api->type(vm, api->arg(vm, 2)) != PYL_T_DICT) {
        api->raise(vm, "pyexpat: handlers must be a dict");
        return PYL_UNDEF;
    }
    {
        int ok = 0;
        isfinal = (int)api->as_int(vm, api->arg(vm, 1), &ok);
        if (!ok) {
            if (!ok)
                api->raise(vm, "pyexpat: isfinal must be int");
            return PYL_UNDEF;
        }
        ok = 0;
        ordered = (int)api->as_int(vm, api->arg(vm, 3), &ok);
        if (!ok)
            ordered = 0;
        ok = 0;
        specified = (int)api->as_int(vm, api->arg(vm, 4), &ok);
        if (!ok)
            specified = 0;
    }
    if (len > 0x7FFFFFFFu) {
        if (len > 0x7FFFFFFFu)
            api->raise(vm, "pyexpat: input too large");
        return PYL_UNDEF;
    }
    // PYL_T_BYTES 同时覆盖 bytes 与可变 bytearray：回调里脚本可清空/扩容后者，而 XML_Parse
    // 仍按原指针读。统一拷贝一份（len==0 不分配），解析期间缓冲不被脚本改动。
    if (len) {
        copy.reset(static_cast<char *>(malloc(len)));
        if (!copy) {
            if (!copy)
                api->raise(vm, "pyexpat: out of memory");
            return PYL_UNDEF;
        }
        memcpy(copy.get(), data, len);
        data = copy.get();
    } else if (!data) {
        data = "";
    }
    ParseCtx &c = po.ctx;
    c.api = api;
    c.vm = vm;
    c.handlers = api->arg(vm, 2);
    c.parser = po.p.get();
    c.ordered = ordered;
    c.specified = specified;
    c.failed = 0;
    c.handlers = PYL_NONE;
    // 先注册本次事件集合（可分配/OOM），再置 in_parse/UserData：注册期异常不得把
    // 解析器留在"递归解析中"状态或留下指向已返回栈帧的 userData。
    c.handlers = api->arg(vm, 2);
    apply_handlers(po.p.get(), c);
    if (api->pending(vm)) { // 注册期 OOM：不得继续解析（M23）
        c.handlers = PYL_NONE;
        return PYL_UNDEF;
    }
    po.in_parse = 1;
    XML_SetUserData(po.p.get(), &c);
    {
        ParseWork w;
        pyl_value e = PYL_NONE;
        int aborted;
        w.parser = po.p.get();
        w.data = data;
        w.len = (int)len;
        w.isfinal = isfinal;
        w.rc = 0;
        aborted = api->pcall_native(vm, parse_work_cb, &w, &e);
        XML_SetUserData(po.p.get(), NULL); // 落点与正常路径都必须摘掉悬空引用
        po.in_parse = 0;
        c.handlers = PYL_NONE; // 不在插件对象里留脚本值（hooks 无 mark 钩子）
        // ABI v9 槽不抛：回调体内 OOM 只登记 pending。解析器状态已不可信：先置毒并释放
        // （H-21：此前 pending 分支直接返回，poisoned 保持 0 且解析器泄漏）。
        if (api->pending(vm)) {
            po.p.reset(); // 释放解析器并置空（XmlParserPtr 属主析构）
            po.poisoned = 1;
            return PYL_UNDEF;
        }
        if (aborted) {
            // pcall_native 落点收到异常（非 ABI v9 槽的 C++ 异常等）：解析器状态不可信，
            // 废弃（handler 深度未复位时 XML_ParserFree 自身 no-op，仅泄漏）并置毒；
            // 再原样重抛该异常。
            po.p.reset();
            po.poisoned = 1;
            if (!api->pending(vm)) {
                if (e != PYL_NONE && e != PYL_UNDEF)
                    api->raise_value(vm, e);
                else
                    api->raise(vm, "pyexpat: parse aborted");
            }
            return PYL_UNDEF;
        }
        rc = w.rc;
    }
    if (c.failed) {
        return err_result(api, vm, -2, (int)XML_GetCurrentLineNumber64(po.p.get()),
                          (int)XML_GetCurrentColumnNumber64(po.p.get()), XML_GetCurrentByteIndex64(po.p.get()),
                          "script callback raised an exception");
    }
    if (rc == XML_STATUS_ERROR) {
        enum XML_Error e = XML_GetErrorCode(po.p.get());
        return err_result(api, vm, (int)e, (int)XML_GetCurrentLineNumber64(po.p.get()),
                          (int)XML_GetCurrentColumnNumber64(po.p.get()), XML_GetCurrentByteIndex64(po.p.get()),
                          XML_ErrorString(e));
    }
    {
        pyl_value l = api->new_list(vm);
        api->list_push(vm, l, api->new_int(vm, 1));
        api->list_push(vm, l, api->new_int(vm, 0));
        api->list_push(vm, l, api->new_int(vm, (int64_t)XML_GetCurrentLineNumber64(po.p.get())));
        api->list_push(vm, l, api->new_int(vm, (int64_t)XML_GetCurrentColumnNumber64(po.p.get())));
        api->list_push(vm, l, api->new_int(vm, XML_GetCurrentByteIndex64(po.p.get())));
        api->list_push(vm, l, api->new_str(vm, "", 0));
        return l;
    }
}

static pyl_value f_set_base(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    ParserObj &po = *static_cast<ParserObj *>(user);
    size_t n = 0;
    const char *s;
    (void)ab;
    (void)kw;
    parser_live(api, vm, po);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (nargs < 1) {
        if (nargs < 1)
            api->raise(vm, "pyexpat: set_base expects str");
        return PYL_UNDEF;
    }
    s = api->str_data(vm, api->arg(vm, 0), &n);
    if (!s) {
        if (!s)
            api->raise(vm, "pyexpat: set_base expects str");
        return PYL_UNDEF;
    }
    // 先分配新缓冲，成功后再替换：malloc 失败时 expat 内部的 base 不得指向已释放内存。
    MallocPtr<char> nb(static_cast<char *>(malloc(n + 1)));
    if (!nb) {
        api->raise(vm, "pyexpat: out of memory");
        return PYL_UNDEF;
    }
    memcpy(nb.get(), s, n);
    nb.get()[n] = '\0';
    if (XML_SetBase(po.p.get(), nb.get()) != XML_STATUS_OK) {
        api->raise(vm, "pyexpat: set_base failed"); // nb 随作用域释放
        return PYL_UNDEF;
    }
    po.base = std::move(nb); // 换持：旧 base 由 MallocPtr 析构释放
    return PYL_NONE;
}

static pyl_value f_get_base(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    ParserObj &po = *static_cast<ParserObj *>(user);
    const XML_Char *b;
    (void)ab;
    (void)nargs;
    (void)kw;
    parser_live(api, vm, po);
    if (api->pending(vm))
        return PYL_UNDEF;
    b = XML_GetBase(po.p.get());
    return b ? api->new_str(vm, b, strlen(b)) : PYL_NONE;
}

static pyl_value f_set_param(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    ParserObj &po = *static_cast<ParserObj *>(user);
    int ok = 0, v;
    (void)ab;
    (void)kw;
    parser_live(api, vm, po);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (nargs < 1) {
        if (nargs < 1)
            api->raise(vm, "pyexpat: set_param_entity_parsing expects int");
        return PYL_UNDEF;
    }
    v = (int)api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok) {
        if (!ok)
            api->raise(vm, "pyexpat: set_param_entity_parsing expects int");
        return PYL_UNDEF;
    }
    XML_SetParamEntityParsing(po.p.get(), (enum XML_ParamEntityParsing)v);
    return api->new_int(vm, 1);
}

// 命名空间前缀模式（minidom）：XML_SetReturnNSTriplet 让名字变成
// "uri<sep>local<sep>prefix"，expatbuilder._parse_ns_name 已能解析三元组。
static pyl_value f_set_return_ns_triplet(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) {
    ParserObj &po = *static_cast<ParserObj *>(user);
    int ok = 0, on = 0;
    (void)ab;
    (void)kw;
    parser_live(api, vm, po);
    if (api->pending(vm))
        return PYL_UNDEF; // 失败须返回 PYL_UNDEF 而非 0（L11）
    if (nargs >= 1)
        on = (int)api->as_int(vm, api->arg(vm, 0), &ok);
    XML_SetReturnNSTriplet(po.p.get(), on ? 1 : 0);
    return api->new_int(vm, 1);
}

static pyl_value f_cur_line(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    XML_Parser p = parser_live(api, vm, *static_cast<ParserObj *>(user));
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!p)
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)XML_GetCurrentLineNumber64(p));
}
static pyl_value f_cur_col(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    XML_Parser p = parser_live(api, vm, *static_cast<ParserObj *>(user));
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!p)
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)XML_GetCurrentColumnNumber64(p));
}
static pyl_value f_cur_byte(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    XML_Parser p = parser_live(api, vm, *static_cast<ParserObj *>(user));
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!p)
        return PYL_UNDEF;
    return api->new_int(vm, XML_GetCurrentByteIndex64(p));
}

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (strcmp(name, "parse") == 0)
        return api->new_function(vm, f_parse, self);
    if (strcmp(name, "set_base") == 0)
        return api->new_function(vm, f_set_base, self);
    if (strcmp(name, "get_base") == 0)
        return api->new_function(vm, f_get_base, self);
    if (strcmp(name, "set_param_entity_parsing") == 0)
        return api->new_function(vm, f_set_param, self);
    if (strcmp(name, "set_return_ns_triplet") == 0)
        return api->new_function(vm, f_set_return_ns_triplet, self);
    if (strcmp(name, "current_line") == 0)
        return api->new_function(vm, f_cur_line, self);
    if (strcmp(name, "current_column") == 0)
        return api->new_function(vm, f_cur_col, self);
    if (strcmp(name, "current_byte_index") == 0)
        return api->new_function(vm, f_cur_byte, self);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：对象由 unique_ptr 建出、建盒成功即移交宿主，这里即属主析构
// （~ParserObj 释放解析器与 base 副本；只释放 C 资源，不触 VM/api）。
static void h_free(void *self) { delete static_cast<ParserObj *>(self); }

// 搬迁 GC：回调期间 handlers 必须始终是当前地址（解析器回调可触发 GC）。
static void h_mark_slots(pyl_vm *vm, void *self, pyl_mark_slots_fn cb, void *ud) {
    ParserObj *po = static_cast<ParserObj *>(self);
    (void)vm;
    if (!po) // 防御：self 为空（建盒失败窗口）时无可枚举槽
        return;
    cb(ud, &po->ctx.handlers);
}

static const pyl_obj_hooks HOOKS = {
    sizeof(pyl_obj_hooks),
    "pyexpat.parser",
    h_getattr,
    NULL,
    h_free,
    0,
    0,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    h_mark_slots,
};

static pyl_value f_new_parser(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char enc[64];
    char sep[4];
    const char *encp = NULL;
    const char *sepp = NULL;
    (void)ab;
    (void)user;
    if (nargs >= 1) {
        if (api->type(vm, api->arg(vm, 0)) == PYL_T_STR) {
            size_t n = 0;
            const char *s = api->str_data(vm, api->arg(vm, 0), &n);
            if (n > 0 && (!s || n >= sizeof enc || memchr(s, '\0', n) != NULL)) {
                api->raise(vm, "pyexpat: invalid encoding name");
                return PYL_UNDEF;
            }
            if (n > 0) {
                memcpy(enc, s, n);
                enc[n] = 0;
                encp = enc;
            }
        } else if (api->type(vm, api->arg(vm, 0)) != PYL_T_NONE) {
            api->raise(vm, "pyexpat: encoding must be str or None");
            return PYL_UNDEF;
        }
    }
    if (nargs >= 2) {
        if (api->type(vm, api->arg(vm, 1)) == PYL_T_STR) {
            size_t n = 0;
            const char *s = api->str_data(vm, api->arg(vm, 1), &n);
            if (!s || n != 1 || s[0] == '\0') {
                if (!s || n != 1 || s[0] == '\0')
                    api->raise(vm, "pyexpat: namespace_separator must be one char");
                return PYL_UNDEF;
            }
            sep[0] = s[0];
            sepp = sep;
        } else if (api->type(vm, api->arg(vm, 1)) != PYL_T_NONE) {
            api->raise(vm, "pyexpat: namespace_separator must be str or None");
            return PYL_UNDEF;
        }
    }
    // 解析器句柄由 XmlParserPtr 持有：后续任何失败出口都自动 XML_ParserFree。
    XmlParserPtr p(sepp ? XML_ParserCreateNS(encp, (XML_Char)sepp[0]) : XML_ParserCreate(encp));
    if (!p) {
        if (!p)
            api->raise(vm, "pyexpat: cannot create parser");
        return PYL_UNDEF;
    }
    // 事件 handler 不在此注册：f_parse 每次按 handlers 字典 apply_handlers（按需注册）。
    XML_SetParamEntityParsing(p.get(), XML_PARAM_ENTITY_PARSING_NEVER);
    // 对象 OOM 走非抛出路径（本模块的错误协议是 pending + 返回哨兵）。
    std::unique_ptr<ParserObj> po(new (std::nothrow) ParserObj());
    if (!po) {
        api->raise(vm, "pyexpat: out of memory");
        return PYL_UNDEF;
    }
    po->p = std::move(p);
    (void)kw;
    pyl_value box;
    return pylua::new_object_protected(api, vm, &HOOKS, po, &box) ? PYL_UNDEF : box;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module_pyexpat(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) try {
    pyl_value m = api->new_module(vm, "pyexpat");
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    api->module_set(vm, m, "new_parser", api->new_function(vm, f_new_parser, NULL));
    api->module_set(vm, m, "XML_PARAM_ENTITY_PARSING_NEVER", api->new_int(vm, XML_PARAM_ENTITY_PARSING_NEVER));
    api->module_set(vm, m, "XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE",
                    api->new_int(vm, XML_PARAM_ENTITY_PARSING_UNLESS_STANDALONE));
    api->module_set(vm, m, "XML_PARAM_ENTITY_PARSING_ALWAYS", api->new_int(vm, XML_PARAM_ENTITY_PARSING_ALWAYS));
    return m;
} catch (...) {
    return api->raise(vm, "pyexpat: C++ exception escaped plugin entry");
}
