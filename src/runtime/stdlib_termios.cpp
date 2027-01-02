// stdlib_termios.cpp — termios 原生模块（POSIX 终端属性/波特率/窗口大小）
//
// 形态：POSIX-only 原生内置模块（Windows 上不注册，import termios 失败，CPython 同型）。
// 语义对齐 CPython Modules/termios.c：
//   * tcgetattr 返回 7 元 list [iflag, oflag, cflag, lflag, ispeed, ospeed, cc]；
//     cc 为 NCCS 个单字节 bytes；非规范模式（ICANON 清空）下 VMIN/VTIME 槽返回 int；
//   * tcsetattr 只接受 7 元 list；cc 元素接受 1 字节 bytes 或 int（tty.setraw 的
//     cfmakeraw 会把 VMIN/VTIME 设为 int）；属性可从 fd 对象经 fileno() 取得；
//   * 系统调用失败抛 termios.error(errno, strerror)（独立异常类，继承 Exception，
//     与 CPython 的 PyErr_NewException("termios.error", NULL, NULL) 一致）；
//   * 负/越界 fd 参数按 fildes 转换规则报 ValueError/OverflowError。
// GC/重入：终端属性原语不保存 GC 引用；fileno() 对象分支与异常实例构造可能重入，
// 期间参数/方法用 Root 持有，其余窗口只做分配/入表，无用户代码。

#include "stdlib_internal.h"

#ifndef _WIN32

#include <cerrno>
#include <climits>
#include <cstring>
#include <sys/ioctl.h>
#include <termios.h>

// VSWTC / VSWTCH 别名（CPython termios.c 同型：部分系统只定义其一）。
#if defined(VSWTCH) && !defined(VSWTC)
#define VSWTC VSWTCH
#endif
#if defined(VSWTC) && !defined(VSWTCH)
#define VSWTCH VSWTC
#endif

namespace pyl {

namespace {

[[noreturn]] static void termios_raise_errno(VM &vm, int eno) {
    std::string msg = std::error_code(eno, std::generic_category()).message();
    Value mv, cls;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "termios"), &mv) &&
        v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE &&
        dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(mv))->globals), pyl_str_c(vm, "error"),
                              &cls) &&
        v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
        // maybe-reentrant: pyl_call 执行 termios.error 构造（Exception.__init__）。
        Value args[2] = {pyl_int(vm, eno),
                         v_ptrv(pyl_str_new(vm, msg.data(), (uint32_t)msg.size(), false))};
        Value inst = pyl_call(vm, cls, args, 2);
        pyl_throw(vm, inst);
    }
    pyl_os_error(vm, eno);
}

static int termios_check_fd(VM &vm, int64_t fd, const char *who) {
    if (fd < 0)
        pyl_error(vm, EXC_VALUE, "file descriptor cannot be a negative integer (%lld)", (long long)fd);
    if (fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "%s: file descriptor out of range", who);
    return (int)fd;
}

// fildes 转换：int 或带 fileno() 方法的对象（CPython Clinic fildes 语义）。
// maybe-reentrant: 非 int 分支调用用户 fileno()（可执行脚本并触发移动 GC）。
static int termios_fd_arg(VM &vm, uint32_t args_base, int idx, const char *who) {
    int64_t fd;
    if (v_as_int64(vm, ARG(idx), &fd))
        return termios_check_fd(vm, fd, who);
    if (v_is_bigint(ARG(idx)))
        pyl_error(vm, EXC_OVERFLOW, "%s: file descriptor out of range", who);
    Root<Value> obj(vm, ARG(idx));
    Value fnv;
    if (!pyl_trygetattr(vm, obj.get(), pyl_str_c(vm, "fileno"), &fnv))
        pyl_error(vm, EXC_TYPE, "%s: argument must be an integer or have a fileno() method", who);
    Root<Value> rfn(vm, fnv);
    Value res = pyl_call(vm, rfn.get(), nullptr, 0);
    if (!v_as_int64(vm, res, &fd)) {
        if (v_is_bigint(res))
            pyl_error(vm, EXC_OVERFLOW, "%s: file descriptor out of range", who);
        pyl_error(vm, EXC_TYPE, "%s: fileno() must return an integer", who);
    }
    return termios_check_fd(vm, fd, who);
}

static int termios_int_arg(VM &vm, uint32_t args_base, int idx, const char *who, const char *name) {
    int64_t v;
    if (!v_as_int64(vm, ARG(idx), &v)) {
        if (v_is_bigint(ARG(idx)))
            pyl_error(vm, EXC_OVERFLOW, "%s: %s out of range", who, name);
        pyl_error(vm, EXC_TYPE, "%s: %s must be int", who, name);
    }
    if (v < INT_MIN || v > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "%s: %s out of range", who, name);
    return (int)v;
}

static void termios_exact_args(VM &vm, int nargs, int n, const char *who) {
    if (nargs < n || nargs > n)
        pyl_error(vm, EXC_TYPE, "%s() takes exactly %d argument%s (%d given)", who, n, n == 1 ? "" : "s", nargs);
}

// tcsetattr 属性字段：按目标 C 类型宽度读取（兼容负值回绕，CPython SET_FROM_LIST 同型）。
static uint64_t termios_field_arg(VM &vm, Value v, int idx, size_t width) {
    int64_t iv;
    if (!v_as_int64(vm, v, &iv)) {
        if (v_is_bigint(v))
            pyl_error(vm, EXC_OVERFLOW, "tcsetattr: attributes[%d] is out of range", idx);
        pyl_error(vm, EXC_TYPE, "tcsetattr: attributes[%d] must be int", idx);
    }
    if (width >= 8)
        return (uint64_t)iv;
    const uint64_t max = (1ULL << (8 * width)) - 1;
    const int64_t min = -(int64_t)(1ULL << (8 * width - 1));
    if (iv < min || (iv >= 0 && (uint64_t)iv > max))
        pyl_error(vm, EXC_OVERFLOW, "tcsetattr: attributes[%d] is out of range", idx);
    return (uint64_t)iv & max;
}

static Value tc_getattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 1, "tcgetattr");
    int fd = termios_fd_arg(vm, args_base, 0, "tcgetattr");
    struct termios mode;
    memset(&mode, 0, sizeof(mode));
    if (tcgetattr(fd, &mode) == -1)
        termios_raise_errno(vm, errno);

    const speed_t ispeed = cfgetispeed(&mode);
    const speed_t ospeed = cfgetospeed(&mode);
    const bool canonical = (mode.c_lflag & ICANON) != 0;

    List *cc = pyl_new_list_n(vm, (uint32_t)NCCS);
    for (int i = 0; i < NCCS; i++) {
        if (!canonical && i == VMIN) {
            list_push(vm, cc, pyl_int(vm, (int64_t)mode.c_cc[i]));
        } else if (!canonical && i == VTIME) {
            list_push(vm, cc, pyl_int(vm, (int64_t)mode.c_cc[i]));
        } else {
            char ch = (char)mode.c_cc[i];
            list_push(vm, cc, v_ptrv(pyl_new_bytes(vm, &ch, 1)));
        }
    }

    List *out = pyl_new_list_n(vm, 7);
    list_push(vm, out, pyl_int(vm, (int64_t)mode.c_iflag));
    list_push(vm, out, pyl_int(vm, (int64_t)mode.c_oflag));
    list_push(vm, out, pyl_int(vm, (int64_t)mode.c_cflag));
    list_push(vm, out, pyl_int(vm, (int64_t)mode.c_lflag));
    list_push(vm, out, pyl_int(vm, (int64_t)ispeed));
    list_push(vm, out, pyl_int(vm, (int64_t)ospeed));
    list_push(vm, out, v_ptrv(cc));
    return v_ptrv(out);
}

static Value tc_setattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "tcsetattr() takes exactly 3 arguments (%d given)", nargs);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "tcsetattr() takes exactly 3 arguments (%d given)", nargs);
    // maybe-reentrant: fd 可为带 fileno() 的对象；之后重新读取 ARG 防止缓存旧槽值。
    int fd = termios_fd_arg(vm, args_base, 0, "tcsetattr");
    int when = termios_int_arg(vm, args_base, 1, "tcsetattr", "when");
    Value term = ARG(2);
    if (!(v_is_ptr(term) && v_ptr(term)->tt == T_LIST) || ((List *)v_ptr(term))->size != 7)
        pyl_error(vm, EXC_TYPE, "tcsetattr, arg 3: must be 7 element list");
    List *attrs = (List *)v_ptr(term);

    struct termios mode;
    memset(&mode, 0, sizeof(mode));
    if (tcgetattr(fd, &mode) == -1)
        termios_raise_errno(vm, errno);

    mode.c_iflag = (tcflag_t)termios_field_arg(vm, attrs->items[0], 0, sizeof(tcflag_t));
    mode.c_oflag = (tcflag_t)termios_field_arg(vm, attrs->items[1], 1, sizeof(tcflag_t));
    mode.c_cflag = (tcflag_t)termios_field_arg(vm, attrs->items[2], 2, sizeof(tcflag_t));
    mode.c_lflag = (tcflag_t)termios_field_arg(vm, attrs->items[3], 3, sizeof(tcflag_t));
    const speed_t ispeed = (speed_t)termios_field_arg(vm, attrs->items[4], 4, sizeof(speed_t));
    const speed_t ospeed = (speed_t)termios_field_arg(vm, attrs->items[5], 5, sizeof(speed_t));

    Value ccv = attrs->items[6];
    if (!(v_is_ptr(ccv) && v_ptr(ccv)->tt == T_LIST) || ((List *)v_ptr(ccv))->size != (uint32_t)NCCS)
        pyl_error(vm, EXC_TYPE, "tcsetattr: attributes[6] must be %d element list", (int)NCCS);
    List *cc = (List *)v_ptr(ccv);
    for (int i = 0; i < NCCS; i++) {
        Value e = cc->items[i];
        if (v_is_ptr(e) && v_ptr(e)->tt == T_BYTES && ((Bytes *)v_ptr(e))->len == 1) {
            mode.c_cc[i] = (cc_t)(unsigned char)((Bytes *)v_ptr(e))->data[0];
        } else {
            int64_t iv;
            if (!v_as_int64(vm, e, &iv)) {
                if (v_is_bigint(e))
                    pyl_error(vm, EXC_OVERFLOW, "tcsetattr: c_cc element out of range");
                pyl_error(vm, EXC_TYPE,
                          "tcsetattr: elements of attributes must be bytes objects of length 1 or integers");
            }
            if (iv < 0 || iv > 255)
                pyl_error(vm, EXC_VALUE, "tcsetattr: c_cc element out of range");
            mode.c_cc[i] = (cc_t)iv;
        }
    }

    if (cfsetispeed(&mode, ispeed) == -1)
        termios_raise_errno(vm, errno);
    if (cfsetospeed(&mode, ospeed) == -1)
        termios_raise_errno(vm, errno);
    if (tcsetattr(fd, when, &mode) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
}

static Value tc_sendbreak(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 2, "tcsendbreak");
    int fd = termios_fd_arg(vm, args_base, 0, "tcsendbreak");
    int duration = termios_int_arg(vm, args_base, 1, "tcsendbreak", "duration");
    if (tcsendbreak(fd, duration) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
}

static Value tc_drain(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 1, "tcdrain");
    int fd = termios_fd_arg(vm, args_base, 0, "tcdrain");
    if (tcdrain(fd) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
}

static Value tc_flush(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 2, "tcflush");
    int fd = termios_fd_arg(vm, args_base, 0, "tcflush");
    int queue = termios_int_arg(vm, args_base, 1, "tcflush", "queue");
    if (tcflush(fd, queue) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
}

static Value tc_flow(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 2, "tcflow");
    int fd = termios_fd_arg(vm, args_base, 0, "tcflow");
    int action = termios_int_arg(vm, args_base, 1, "tcflow", "action");
    if (tcflow(fd, action) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
}

static Value tc_getwinsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    termios_exact_args(vm, nargs, 1, "tcgetwinsize");
    int fd = termios_fd_arg(vm, args_base, 0, "tcgetwinsize");
#if defined(TIOCGWINSZ)
    struct winsize w;
    memset(&w, 0, sizeof(w));
    if (ioctl(fd, TIOCGWINSZ, &w) == -1)
        termios_raise_errno(vm, errno);
    Value vals[2] = {pyl_int(vm, (int64_t)w.ws_row), pyl_int(vm, (int64_t)w.ws_col)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
#elif defined(TIOCGSIZE)
    struct ttysize s;
    memset(&s, 0, sizeof(s));
    if (ioctl(fd, TIOCGSIZE, &s) == -1)
        termios_raise_errno(vm, errno);
    Value vals[2] = {pyl_int(vm, (int64_t)s.ts_lines), pyl_int(vm, (int64_t)s.ts_cols)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
#else
    pyl_error(vm, EXC_NOT_IMPL, "requires termios.TIOCGWINSZ and/or termios.TIOCGSIZE");
#endif
}

static Value tc_setwinsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "tcsetwinsize() takes exactly 2 arguments (%d given)", nargs);
    // maybe-reentrant: fd 可为带 fileno() 的对象；之后重新读取 ARG(1)。
    int fd = termios_fd_arg(vm, args_base, 0, "tcsetwinsize");
    Value winsz = ARG(1);
    bool seq = v_is_ptr(winsz) && (v_ptr(winsz)->tt == T_TUPLE || v_ptr(winsz)->tt == T_LIST);
    uint32_t n = 0;
    const Value *items = nullptr;
    if (seq) {
        if (v_ptr(winsz)->tt == T_TUPLE) {
            Tuple *t = (Tuple *)v_ptr(winsz);
            n = t->len;
            items = t->items;
        } else {
            List *l = (List *)v_ptr(winsz);
            n = l->size;
            items = l->items;
        }
    }
    if (!seq || n != 2)
        pyl_error(vm, EXC_TYPE, "tcsetwinsize, arg 2: must be a two-item sequence");
    int64_t w0, w1;
    if (!v_as_int64(vm, items[0], &w0) || !v_as_int64(vm, items[1], &w1))
        pyl_error(vm, EXC_TYPE, "tcsetwinsize: winsize items must be int");
    if (w0 < 0 || w0 > USHRT_MAX || w1 < 0 || w1 > USHRT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "winsize value(s) out of range.");
#if defined(TIOCGWINSZ) && defined(TIOCSWINSZ)
    struct winsize w;
    memset(&w, 0, sizeof(w));
    if (ioctl(fd, TIOCGWINSZ, &w) == -1)
        termios_raise_errno(vm, errno);
    w.ws_row = (unsigned short)w0;
    w.ws_col = (unsigned short)w1;
    if (ioctl(fd, TIOCSWINSZ, &w) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
#elif defined(TIOCGSIZE) && defined(TIOCSSIZE)
    struct ttysize s;
    memset(&s, 0, sizeof(s));
    if (ioctl(fd, TIOCGSIZE, &s) == -1)
        termios_raise_errno(vm, errno);
    s.ts_lines = (int)w0;
    s.ts_cols = (int)w1;
    if (ioctl(fd, TIOCSSIZE, &s) == -1)
        termios_raise_errno(vm, errno);
    return VAL_NONE;
#else
    pyl_error(vm, EXC_NOT_IMPL,
              "requires termios.TIOCGWINSZ, termios.TIOCSWINSZ and/or termios.TIOCGSIZE, termios.TIOCSSIZE");
#endif
}

} // namespace

void stdlib_reg_termios(VM &vm) {
    Root<Module> m(vm, stdlib_new_module(vm, "termios"));

    // termios.error（独立异常类，继承 Exception；系统调用失败抛其实例）
    {
        Value cc;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc) &&
            vm.exc_types[EXC_EXCEPTION]) {
            // maybe-reentrant: pyl_call 执行 prelude 建类脚本；实参在入口压栈成根。
            Value name_v = v_ptrv(pyl_str_c(vm, "error"));
            Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
            Value bases_v = v_ptrv(pyl_new_tuple(vm, bases, 1));
            Dict *cdict = pyl_new_dict(vm);
            dict_set_str_internal(vm, ::pyl::root_arg(vm, cdict), pyl_str_c(vm, "__module__"),
                                  v_ptrv(pyl_str_c(vm, "termios")));
            Value dict_v = v_ptrv(cdict);
            Value args[3] = {name_v, bases_v, dict_v};
            Root<Value> rcls(vm, pyl_call(vm, cc, args, 3));
            Str *errk = pyl_str_c(vm, "error");
            dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), errk, rcls.get());
        }
    }

    stdlib_mod_fn(vm, m.operator->(), "tcgetattr", tc_getattr);
    stdlib_mod_fn(vm, m.operator->(), "tcsetattr", tc_setattr);
    stdlib_mod_fn(vm, m.operator->(), "tcsendbreak", tc_sendbreak);
    stdlib_mod_fn(vm, m.operator->(), "tcdrain", tc_drain);
    stdlib_mod_fn(vm, m.operator->(), "tcflush", tc_flush);
    stdlib_mod_fn(vm, m.operator->(), "tcflow", tc_flow);
    stdlib_mod_fn(vm, m.operator->(), "tcgetwinsize", tc_getwinsize);
    stdlib_mod_fn(vm, m.operator->(), "tcsetwinsize", tc_setwinsize);

#define TC_CONST(x) stdlib_mod_num(vm, m.operator->(), #x, (double)(x))
    TC_CONST(B0);
    TC_CONST(B50);
    TC_CONST(B75);
    TC_CONST(B110);
    TC_CONST(B134);
    TC_CONST(B150);
    TC_CONST(B200);
    TC_CONST(B300);
    TC_CONST(B600);
    TC_CONST(B1200);
    TC_CONST(B1800);
    TC_CONST(B2400);
    TC_CONST(B4800);
    TC_CONST(B9600);
    TC_CONST(B19200);
    TC_CONST(B38400);
#ifdef B57600
    TC_CONST(B57600);
#endif
#ifdef B115200
    TC_CONST(B115200);
#endif
#ifdef B230400
    TC_CONST(B230400);
#endif
#ifdef B460800
    TC_CONST(B460800);
#endif
#ifdef B500000
    TC_CONST(B500000);
#endif
#ifdef B576000
    TC_CONST(B576000);
#endif
#ifdef B921600
    TC_CONST(B921600);
#endif
#ifdef B1000000
    TC_CONST(B1000000);
#endif
#ifdef B1152000
    TC_CONST(B1152000);
#endif
#ifdef B1500000
    TC_CONST(B1500000);
#endif
#ifdef B2000000
    TC_CONST(B2000000);
#endif
#ifdef B2500000
    TC_CONST(B2500000);
#endif
#ifdef B3000000
    TC_CONST(B3000000);
#endif
#ifdef B3500000
    TC_CONST(B3500000);
#endif
#ifdef B4000000
    TC_CONST(B4000000);
#endif
#ifdef CBAUDEX
    TC_CONST(CBAUDEX);
#endif
    TC_CONST(TCSANOW);
    TC_CONST(TCSADRAIN);
    TC_CONST(TCSAFLUSH);
#ifdef TCSASOFT
    TC_CONST(TCSASOFT);
#endif
    TC_CONST(TCIFLUSH);
    TC_CONST(TCOFLUSH);
    TC_CONST(TCIOFLUSH);
    TC_CONST(TCOOFF);
    TC_CONST(TCOON);
    TC_CONST(TCIOFF);
    TC_CONST(TCION);
    TC_CONST(IGNBRK);
    TC_CONST(BRKINT);
    TC_CONST(IGNPAR);
    TC_CONST(PARMRK);
    TC_CONST(INPCK);
    TC_CONST(ISTRIP);
    TC_CONST(INLCR);
    TC_CONST(IGNCR);
    TC_CONST(ICRNL);
#ifdef IUCLC
    TC_CONST(IUCLC);
#endif
    TC_CONST(IXON);
    TC_CONST(IXANY);
    TC_CONST(IXOFF);
#ifdef IMAXBEL
    TC_CONST(IMAXBEL);
#endif
#ifdef IUTF8
    TC_CONST(IUTF8);
#endif
    TC_CONST(OPOST);
#ifdef OLCUC
    TC_CONST(OLCUC);
#endif
#ifdef ONLCR
    TC_CONST(ONLCR);
#endif
#ifdef OCRNL
    TC_CONST(OCRNL);
#endif
#ifdef ONOCR
    TC_CONST(ONOCR);
#endif
#ifdef ONLRET
    TC_CONST(ONLRET);
#endif
#ifdef OFILL
    TC_CONST(OFILL);
#endif
#ifdef OFDEL
    TC_CONST(OFDEL);
#endif
#ifdef OXTABS
    TC_CONST(OXTABS);
#endif
#ifdef ONOEOT
    TC_CONST(ONOEOT);
#endif
#ifdef NLDLY
    TC_CONST(NLDLY);
#endif
#ifdef CRDLY
    TC_CONST(CRDLY);
#endif
#ifdef TABDLY
    TC_CONST(TABDLY);
#endif
#ifdef BSDLY
    TC_CONST(BSDLY);
#endif
#ifdef VTDLY
    TC_CONST(VTDLY);
#endif
#ifdef FFDLY
    TC_CONST(FFDLY);
#endif
#ifdef NL0
    TC_CONST(NL0);
#endif
#ifdef NL1
    TC_CONST(NL1);
#endif
#ifdef NL2
    TC_CONST(NL2);
#endif
#ifdef NL3
    TC_CONST(NL3);
#endif
#ifdef CR0
    TC_CONST(CR0);
#endif
#ifdef CR1
    TC_CONST(CR1);
#endif
#ifdef CR2
    TC_CONST(CR2);
#endif
#ifdef CR3
    TC_CONST(CR3);
#endif
#ifdef TAB0
    TC_CONST(TAB0);
#endif
#ifdef TAB1
    TC_CONST(TAB1);
#endif
#ifdef TAB2
    TC_CONST(TAB2);
#endif
#ifdef TAB3
    TC_CONST(TAB3);
#endif
#ifdef XTABS
    TC_CONST(XTABS);
#endif
#ifdef BS0
    TC_CONST(BS0);
#endif
#ifdef BS1
    TC_CONST(BS1);
#endif
#ifdef VT0
    TC_CONST(VT0);
#endif
#ifdef VT1
    TC_CONST(VT1);
#endif
#ifdef FF0
    TC_CONST(FF0);
#endif
#ifdef FF1
    TC_CONST(FF1);
#endif
#ifdef CIGNORE
    TC_CONST(CIGNORE);
#endif
    TC_CONST(CSIZE);
    TC_CONST(CSTOPB);
    TC_CONST(CREAD);
    TC_CONST(PARENB);
    TC_CONST(PARODD);
    TC_CONST(HUPCL);
    TC_CONST(CLOCAL);
#ifdef CIBAUD
    TC_CONST(CIBAUD);
#endif
#ifdef CRTSCTS
    TC_CONST(CRTSCTS);
#endif
#ifdef CRTS_IFLOW
    TC_CONST(CRTS_IFLOW);
#endif
#ifdef CDTR_IFLOW
    TC_CONST(CDTR_IFLOW);
#endif
#ifdef CDSR_OFLOW
    TC_CONST(CDSR_OFLOW);
#endif
#ifdef CCTS_OFLOW
    TC_CONST(CCTS_OFLOW);
#endif
#ifdef CCAR_OFLOW
    TC_CONST(CCAR_OFLOW);
#endif
#ifdef MDMBUF
    TC_CONST(MDMBUF);
#endif
    TC_CONST(CS5);
    TC_CONST(CS6);
    TC_CONST(CS7);
    TC_CONST(CS8);
#ifdef ALTWERASE
    TC_CONST(ALTWERASE);
#endif
    TC_CONST(ISIG);
    TC_CONST(ICANON);
#ifdef XCASE
    TC_CONST(XCASE);
#endif
    TC_CONST(ECHO);
    TC_CONST(ECHOE);
    TC_CONST(ECHOK);
    TC_CONST(ECHONL);
#ifdef ECHOCTL
    TC_CONST(ECHOCTL);
#endif
#ifdef ECHOPRT
    TC_CONST(ECHOPRT);
#endif
#ifdef ECHOKE
    TC_CONST(ECHOKE);
#endif
#ifdef FLUSHO
    TC_CONST(FLUSHO);
#endif
#ifdef NOKERNINFO
    TC_CONST(NOKERNINFO);
#endif
    TC_CONST(NOFLSH);
    TC_CONST(TOSTOP);
#ifdef PENDIN
    TC_CONST(PENDIN);
#endif
    TC_CONST(IEXTEN);
#ifdef EXTPROC
    TC_CONST(EXTPROC);
#endif
    TC_CONST(VINTR);
    TC_CONST(VQUIT);
    TC_CONST(VERASE);
    TC_CONST(VKILL);
    TC_CONST(VEOF);
    TC_CONST(VTIME);
#ifdef VSTATUS
    TC_CONST(VSTATUS);
#endif
    TC_CONST(VMIN);
#ifdef VSWTC
    TC_CONST(VSWTC);
    TC_CONST(VSWTCH);
#endif
    TC_CONST(VSTART);
    TC_CONST(VSTOP);
    TC_CONST(VSUSP);
#ifdef VDSUSP
    TC_CONST(VDSUSP);
#endif
    TC_CONST(VEOL);
#ifdef VREPRINT
    TC_CONST(VREPRINT);
#endif
#ifdef VDISCARD
    TC_CONST(VDISCARD);
#endif
#ifdef VWERASE
    TC_CONST(VWERASE);
#endif
#ifdef VLNEXT
    TC_CONST(VLNEXT);
#endif
#ifdef VEOL2
    TC_CONST(VEOL2);
#endif
#ifdef B7200
    TC_CONST(B7200);
#endif
#ifdef B14400
    TC_CONST(B14400);
#endif
#ifdef B28800
    TC_CONST(B28800);
#endif
#ifdef B76800
    TC_CONST(B76800);
#endif
#ifdef B460800
#endif
#ifdef B500000
#endif
#ifdef B576000
#endif
#ifdef B921600
#endif
#ifdef B1000000
#endif
#ifdef B1152000
#endif
#ifdef B1500000
#endif
#ifdef B2000000
#endif
#ifdef B2500000
#endif
#ifdef B3000000
#endif
#ifdef B3500000
#endif
#ifdef B4000000
#endif
#ifdef CBAUD
    TC_CONST(CBAUD);
#endif
#ifdef CDEL
    TC_CONST(CDEL);
#endif
#ifdef CDSUSP
    TC_CONST(CDSUSP);
#endif
#ifdef CEOF
    TC_CONST(CEOF);
#endif
#ifdef CEOL
    TC_CONST(CEOL);
#endif
#ifdef CEOL2
    TC_CONST(CEOL2);
#endif
#ifdef CEOT
    TC_CONST(CEOT);
#endif
#ifdef CERASE
    TC_CONST(CERASE);
#endif
#ifdef CESC
    TC_CONST(CESC);
#endif
#ifdef CFLUSH
    TC_CONST(CFLUSH);
#endif
#ifdef CINTR
    TC_CONST(CINTR);
#endif
#ifdef CKILL
    TC_CONST(CKILL);
#endif
#ifdef CLNEXT
    TC_CONST(CLNEXT);
#endif
#ifdef CNUL
    TC_CONST(CNUL);
#endif
#ifdef COMMON
    TC_CONST(COMMON);
#endif
#ifdef CQUIT
    TC_CONST(CQUIT);
#endif
#ifdef CRPRNT
    TC_CONST(CRPRNT);
#endif
#ifdef CSTART
    TC_CONST(CSTART);
#endif
#ifdef CSTOP
    TC_CONST(CSTOP);
#endif
#ifdef CSUSP
    TC_CONST(CSUSP);
#endif
#ifdef CSWTCH
    TC_CONST(CSWTCH);
#endif
#ifdef CWERASE
    TC_CONST(CWERASE);
#endif
#ifdef EXTA
    TC_CONST(EXTA);
#endif
#ifdef EXTB
    TC_CONST(EXTB);
#endif
#ifdef FIOASYNC
    TC_CONST(FIOASYNC);
#endif
#ifdef FIOCLEX
    TC_CONST(FIOCLEX);
#endif
#ifdef FIONBIO
    TC_CONST(FIONBIO);
#endif
#ifdef FIONCLEX
    TC_CONST(FIONCLEX);
#endif
#ifdef FIONREAD
    TC_CONST(FIONREAD);
#endif
#ifdef IBSHIFT
    TC_CONST(IBSHIFT);
#endif
#ifdef INIT_C_CC
    TC_CONST(INIT_C_CC);
#endif
#ifdef IOCSIZE_MASK
    TC_CONST(IOCSIZE_MASK);
#endif
#ifdef IOCSIZE_SHIFT
    TC_CONST(IOCSIZE_SHIFT);
#endif
#ifdef NCC
    TC_CONST(NCC);
#endif
#ifdef NCCS
    TC_CONST(NCCS);
#endif
#ifdef NSWTCH
    TC_CONST(NSWTCH);
#endif
#ifdef N_MOUSE
    TC_CONST(N_MOUSE);
#endif
#ifdef N_PPP
    TC_CONST(N_PPP);
#endif
#ifdef N_SLIP
    TC_CONST(N_SLIP);
#endif
#ifdef N_STRIP
    TC_CONST(N_STRIP);
#endif
#ifdef N_TTY
    TC_CONST(N_TTY);
#endif
#ifdef TCFLSH
    TC_CONST(TCFLSH);
#endif
#ifdef TCGETA
    TC_CONST(TCGETA);
#endif
#ifdef TCGETS
    TC_CONST(TCGETS);
#endif
#ifdef TCSBRK
    TC_CONST(TCSBRK);
#endif
#ifdef TCSBRKP
    TC_CONST(TCSBRKP);
#endif
#ifdef TCSETA
    TC_CONST(TCSETA);
#endif
#ifdef TCSETAF
    TC_CONST(TCSETAF);
#endif
#ifdef TCSETAW
    TC_CONST(TCSETAW);
#endif
#ifdef TCSETS
    TC_CONST(TCSETS);
#endif
#ifdef TCSETSF
    TC_CONST(TCSETSF);
#endif
#ifdef TCSETSW
    TC_CONST(TCSETSW);
#endif
#ifdef TCXONC
    TC_CONST(TCXONC);
#endif
#ifdef TIOCCONS
    TC_CONST(TIOCCONS);
#endif
#ifdef TIOCEXCL
    TC_CONST(TIOCEXCL);
#endif
#ifdef TIOCGETD
    TC_CONST(TIOCGETD);
#endif
#ifdef TIOCGICOUNT
    TC_CONST(TIOCGICOUNT);
#endif
#ifdef TIOCGLCKTRMIOS
    TC_CONST(TIOCGLCKTRMIOS);
#endif
#ifdef TIOCGPGRP
    TC_CONST(TIOCGPGRP);
#endif
#ifdef TIOCGSERIAL
    TC_CONST(TIOCGSERIAL);
#endif
#ifdef TIOCGSIZE
    TC_CONST(TIOCGSIZE);
#endif
#ifdef TIOCGSOFTCAR
    TC_CONST(TIOCGSOFTCAR);
#endif
#ifdef TIOCGWINSZ
    TC_CONST(TIOCGWINSZ);
#endif
#ifdef TIOCINQ
    TC_CONST(TIOCINQ);
#endif
#ifdef TIOCLINUX
    TC_CONST(TIOCLINUX);
#endif
#ifdef TIOCMBIC
    TC_CONST(TIOCMBIC);
#endif
#ifdef TIOCMBIS
    TC_CONST(TIOCMBIS);
#endif
#ifdef TIOCMGET
    TC_CONST(TIOCMGET);
#endif
#ifdef TIOCMIWAIT
    TC_CONST(TIOCMIWAIT);
#endif
#ifdef TIOCMSET
    TC_CONST(TIOCMSET);
#endif
#ifdef TIOCM_CAR
    TC_CONST(TIOCM_CAR);
#endif
#ifdef TIOCM_CD
    TC_CONST(TIOCM_CD);
#endif
#ifdef TIOCM_CTS
    TC_CONST(TIOCM_CTS);
#endif
#ifdef TIOCM_DSR
    TC_CONST(TIOCM_DSR);
#endif
#ifdef TIOCM_DTR
    TC_CONST(TIOCM_DTR);
#endif
#ifdef TIOCM_LE
    TC_CONST(TIOCM_LE);
#endif
#ifdef TIOCM_RI
    TC_CONST(TIOCM_RI);
#endif
#ifdef TIOCM_RNG
    TC_CONST(TIOCM_RNG);
#endif
#ifdef TIOCM_RTS
    TC_CONST(TIOCM_RTS);
#endif
#ifdef TIOCM_SR
    TC_CONST(TIOCM_SR);
#endif
#ifdef TIOCM_ST
    TC_CONST(TIOCM_ST);
#endif
#ifdef TIOCNOTTY
    TC_CONST(TIOCNOTTY);
#endif
#ifdef TIOCNXCL
    TC_CONST(TIOCNXCL);
#endif
#ifdef TIOCOUTQ
    TC_CONST(TIOCOUTQ);
#endif
#ifdef TIOCPKT
    TC_CONST(TIOCPKT);
#endif
#ifdef TIOCPKT_DATA
    TC_CONST(TIOCPKT_DATA);
#endif
#ifdef TIOCPKT_DOSTOP
    TC_CONST(TIOCPKT_DOSTOP);
#endif
#ifdef TIOCPKT_FLUSHREAD
    TC_CONST(TIOCPKT_FLUSHREAD);
#endif
#ifdef TIOCPKT_FLUSHWRITE
    TC_CONST(TIOCPKT_FLUSHWRITE);
#endif
#ifdef TIOCPKT_NOSTOP
    TC_CONST(TIOCPKT_NOSTOP);
#endif
#ifdef TIOCPKT_START
    TC_CONST(TIOCPKT_START);
#endif
#ifdef TIOCPKT_STOP
    TC_CONST(TIOCPKT_STOP);
#endif
#ifdef TIOCSCTTY
    TC_CONST(TIOCSCTTY);
#endif
#ifdef TIOCSERCONFIG
    TC_CONST(TIOCSERCONFIG);
#endif
#ifdef TIOCSERGETLSR
    TC_CONST(TIOCSERGETLSR);
#endif
#ifdef TIOCSERGETMULTI
    TC_CONST(TIOCSERGETMULTI);
#endif
#ifdef TIOCSERGSTRUCT
    TC_CONST(TIOCSERGSTRUCT);
#endif
#ifdef TIOCSERGWILD
    TC_CONST(TIOCSERGWILD);
#endif
#ifdef TIOCSERSETMULTI
    TC_CONST(TIOCSERSETMULTI);
#endif
#ifdef TIOCSERSWILD
    TC_CONST(TIOCSERSWILD);
#endif
#ifdef TIOCSER_TEMT
    TC_CONST(TIOCSER_TEMT);
#endif
#ifdef TIOCSETD
    TC_CONST(TIOCSETD);
#endif
#ifdef TIOCSLCKTRMIOS
    TC_CONST(TIOCSLCKTRMIOS);
#endif
#ifdef TIOCSPGRP
    TC_CONST(TIOCSPGRP);
#endif
#ifdef TIOCSSERIAL
    TC_CONST(TIOCSSERIAL);
#endif
#ifdef TIOCSSIZE
    TC_CONST(TIOCSSIZE);
#endif
#ifdef TIOCSSOFTCAR
    TC_CONST(TIOCSSOFTCAR);
#endif
#ifdef TIOCSTI
    TC_CONST(TIOCSTI);
#endif
#ifdef TIOCSWINSZ
    TC_CONST(TIOCSWINSZ);
#endif
#ifdef TIOCTTYGSTRUCT
    TC_CONST(TIOCTTYGSTRUCT);
#endif
#ifdef _POSIX_VDISABLE
    TC_CONST(_POSIX_VDISABLE);
#endif
#undef TC_CONST
}

} // namespace pyl

#endif // !_WIN32
