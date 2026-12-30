// stdlib_ospath.cpp — os.path 热路径原生函数
#include "stdlib_os_internal.h"

namespace pyl {

// ---- os.path 热路径小函数（join/basename/dirname/splitext/abspath）：保留原生 ----

#ifdef _WIN32
// 路径段切分，同 ntpath.splitroot（/ 与 \ 都当分隔符）
static void osp_splitroot_win(const char *p, uint32_t n, std::string &drv, std::string &root, std::string &tail) {
    auto issep = [](char c) { return c == '/' || c == '\\'; };
    drv.clear();
    root.clear();
    tail.clear();
    if (n >= 1 && issep(p[0])) {
        if (n >= 2 && issep(p[1])) {
            int index = -1, index2 = -1; // 主机名后的分隔符 / 共享名后的分隔符
            for (uint32_t i = 2; i < n && index < 0; i++)
                if (issep(p[i]))
                    index = (int)i;
            for (uint32_t i = (uint32_t)(index + 1); index >= 0 && i < n && index2 < 0; i++)
                if (issep(p[i]))
                    index2 = (int)i;
            if (index < 0 || index2 < 0) { // "//"、"//host"、"//host/share"：整体是盘符
                drv.assign(p, n);
                return;
            }
            drv.assign(p, (size_t)index2);
            root.assign(p + index2, 1);
            tail.assign(p + index2 + 1, n - (size_t)index2 - 1);
            return;
        }
        root.assign(p, 1); // 有根、无盘符
        tail.assign(p + 1, n - 1);
        return;
    }
    if (n >= 2 && p[1] == ':') {
        drv.assign(p, 2);
        if (n >= 3 && issep(p[2])) {
            root.assign(p + 2, 1);
            tail.assign(p + 3, n - 3);
        } else {
            tail.assign(p + 2, n - 2);
        }
        return;
    }
    tail.assign(p, n);
}
#endif
Value osp_join(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
#ifdef _WIN32
    std::string drv, root, body;
    auto same_drive = [](const std::string &a, const std::string &b) {
        if (a.size() != b.size())
            return false;
        for (size_t q = 0; q < a.size(); q++)
            if (tolower((unsigned char)a[q]) != tolower((unsigned char)b[q]))
                return false;
        return true;
    };
    for (int i = 0; i < nargs; i++) {
        Str *part = arg_str(vm, args_base, i, "join");
        std::string pd, pr, pt;
        osp_splitroot_win(part->data, part->len, pd, pr, pt);
        if (i == 0) {
            drv = pd;
            root = pr;
            body = pt;
            continue;
        }
        if (!pr.empty()) { // 绝对路径（有根）：根与余部换掉；带盘符或原本无盘符时连盘符一起换
            if (!pd.empty() || drv.empty())
                drv = pd;
            root = pr;
            body = pt;
            continue;
        } else if (!pd.empty() && pd != drv) { // 相对路径但带盘符
            if (!same_drive(pd, drv)) {        // 另一个盘：整段换掉
                drv = pd;
                root = pr;
                body = pt;
                continue;
            }
            drv = pd; // 同一个盘、大小写不同：以本段为准
        }
        if (!body.empty() && body.back() != '\\' && body.back() != '/')
            body += '\\';
        body += pt;
    }
    std::string out = drv; // 余部非空、无根、盘符不以冒号或分隔符结尾（UNC 头）→ 中间补一个分隔符
    if (!body.empty() && root.empty() && !drv.empty() && drv.back() != ':' && drv.back() != '/' && drv.back() != '\\')
        out += '\\';
    out += root;
    out += body;
#else
    std::string body;
    for (int i = 0; i < nargs; i++) {
        Str *part = arg_str(vm, args_base, i, "join");
        std::string piece;
        piece.assign(part->data, part->len);
        if (i == 0) {
            body = piece;
            continue;
        }
        if (!piece.empty() && piece[0] == '/')
            body = piece; // 绝对路径：整段换掉
        else if (body.empty() || body.back() == '/')
            body += piece;
        else
            body += "/" + piece;
    }
    std::string out = body;
#endif
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
#ifdef _WIN32
#define OSP_SEPS "/\\"
#else
#define OSP_SEPS "/"
#endif
static inline bool osp_issep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}
// basename/dirname 按 CPython ntpath.split / posixpath.split
static void osp_tail(Str *p, std::string &prefix, std::string &tail) {
#ifdef _WIN32
    std::string drv, root;
    osp_splitroot_win(p->data, p->len, drv, root, tail);
    prefix = drv + root;
#else
    tail.clear();
    if (p->len && p->data[0] == '/') {
        prefix = "/";
        tail.assign(p->data + 1, p->len - 1);
    } else {
        prefix.clear();
        tail.assign(p->data, p->len);
    }
#endif
}
Value osp_basename(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::string prefix, tail;
    osp_tail(arg_str(vm, args_base, 0, "basename"), prefix, tail);
    size_t i = tail.find_last_of(OSP_SEPS);
    std::string out = i == std::string::npos ? tail : tail.substr(i + 1);
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
Value osp_dirname(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::string prefix, tail;
    osp_tail(arg_str(vm, args_base, 0, "dirname"), prefix, tail);
    size_t i = tail.find_last_of(OSP_SEPS);
    std::string head = i == std::string::npos ? std::string() : tail.substr(0, i);
    while (!head.empty() && osp_issep(head.back()))
        head.pop_back();
    std::string out = prefix + head;
    return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
Value osp_splitext(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *p = arg_str(vm, args_base, 0, "splitext");
    // 文件名内最后一个 '.'；名首到点之间若全是点（".bashrc"、".."）不算扩展名
    size_t sep = p->len;
    while (sep > 0 && !osp_issep(p->data[sep - 1]))
        sep--;
    size_t dot = p->len;
    while (dot > sep && p->data[dot - 1] != '.')
        dot--;
    bool has_ext = false; // 点之前（文件名内）有非点字符才算扩展名
    for (size_t i = sep; dot > sep && i < dot - 1; i++)
        if (p->data[i] != '.') {
            has_ext = true;
            break;
        }
    Value items[2];
    if (!has_ext) {
        items[0] = v_ptrv(p);
        items[1] = v_ptrv(pyl_str_c(vm, ""));
    } else {
        items[0] = v_ptrv(pyl_str_new(vm, p->data, (uint32_t)(dot - 1), false));
        items[1] = v_ptrv(pyl_str_new(vm, p->data + dot - 1, p->len - (uint32_t)(dot - 1), false));
    }
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}

Value osp_abspath(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    Str *in = arg_str(vm, args_base, 0, "abspath");
    fs::path p = fs::absolute(osp_path(in->len ? in : pyl_str_c(vm, ".")), ec).lexically_normal();
#ifdef _WIN32
    std::string s = wide_result_u8(p.wstring());
    // CPython ntpath.abspath 输出反斜杠：lexically_normal 产出的 '/' 统一改写
    for (auto &ch : s)
        if (ch == '/')
            ch = '\\';
    // 去尾分隔符到根为止（CPython：abspath("x/") 得 "...\\x"；根 "D:\\"、"\\"、UNC 头 "\\\\host\\share\\"
    // 保留）。rootlen = 根长度
    size_t rootlen = 0;
    if (s.size() >= 2 && s[1] == ':')
        rootlen = (s.size() >= 3 && s[2] == '\\') ? 3 : 2;
    else if (s.size() >= 2 && s[0] == '\\' && s[1] == '\\') {
        rootlen = 2;
        int n = 0;
        for (size_t k = 2; k < s.size() && n < 2; k++)
            if (s[k] == '\\') {
                n++;
                rootlen = k + 1;
            }
    } else if (!s.empty() && s[0] == '\\')
        rootlen = 1;
    while (s.size() > rootlen && s.back() == '\\')
        s.pop_back();
#else
    std::string s = narrow_result_u8(p.string());
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
#endif
    return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}

Value osp_getsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    std::error_code ec;
    uintmax_t sz = fs::file_size(osp_path(arg_str(vm, args_base, 0, "getsize")), ec);
    if (ec)
        pyl_os_error(vm, stdlib_ec_errno(ec), arg_str(vm, args_base, 0, "getsize"));
    return pyl_int(vm, (int64_t)sz);
}

} // namespace pyl
