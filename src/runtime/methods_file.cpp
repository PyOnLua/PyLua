// methods_file.cpp — file I/O 方法实现
#include "runtime_internal.h"

namespace pyl {

// ---------------- file ----
static File *as_file(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_FILE))
        pyl_error(vm, EXC_TYPE, "expected file object, got '%s'", pyl_type_name(vm, v));
    return (File *)v_ptr(v);
}
static void file_check_open(VM &vm, File *f) {
    if (f->closed || !file_stream(vm, f))
        pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
}
// 可读性判定与 readable() 同口径；写only 文件读取须报错而非读到实现定义结果（审计-11 L6）
static bool file_is_readable(File *f) {
    return f->std == 3 || (f->mode_s && f->mode_s->len > 0 && f->mode_s->data[0] == 'r') ||
           (f->mode_s && memchr(f->mode_s->data, '+', f->mode_s->len));
}
static void file_check_readable(VM &vm, File *f) {
    file_check_open(vm, f);
    if (!file_is_readable(f))
        pyl_error(vm, EXC_IO, "not readable");
}
// 写路径统一检查：短写/ferror 必须报 OSError，不能静默丢数据（M34）
static size_t file_write_checked(VM &vm, FILE *fp, const void *p, size_t n) {
    size_t w = fwrite(p, 1, n, fp);
    if (w != n || ferror(fp)) {
        clearerr(fp);
        pyl_error(vm, EXC_IO, "write failed");
    }
    return w;
}
static int file_seek64(FILE *fp, int64_t off, int whence);
static int64_t file_tell64(FILE *fp);

Value m_file_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    int64_t n = -1;
    if (MNARG(1) && MARG(1) != VAL_NONE && (!v_as_int64(vm, MARG(1), &n) || n < 0))
        pyl_error(vm, EXC_TYPE, "read size must be non-negative int");
    f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    char buf[8192];
    FILE *fp = file_stream(vm, f);
    if (f->rbuf_on && f->rbuf_pos < f->rbuf_len) {
        uint32_t take = f->rbuf_len - f->rbuf_pos;
        if (n >= 0 && take > (uint64_t)n)
            take = (uint32_t)n;
        sb.put(vm, f->rbuf + f->rbuf_pos, take);
        f->rbuf_pos += take;
        if (n >= 0)
            n -= (int64_t)take;
    }
    // 常规可寻址文件：先探测剩余字节数，二进制全量读直填 Bytes（免 StrBuf 增长与二次拷贝），
    // 文本读按上界预留 StrBuf 容量（避免多轮 realloc）。
    int64_t fsize = -1;
    if (!f->std && n < 0) {
        int64_t cur = file_tell64(fp);
        if (cur >= 0 && file_seek64(fp, 0, SEEK_END) == 0) {
            int64_t end = file_tell64(fp);
            if (end >= cur && file_seek64(fp, cur, SEEK_SET) == 0) {
                fsize = end - cur;
            } else {
                (void)file_seek64(fp, cur, SEEK_SET);
                clearerr(fp);
            }
        } else {
            clearerr(fp);
        }
    }
    if (n < 0 && f->binary && fsize >= 0 && sb.len == 0 && (uint64_t)fsize <= 0x7FFFFFFFull) {
        uint32_t want = (uint32_t)fsize;
        Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + want);
        b->hash = 0;
        b->len = 0;
        uint32_t got = 0;
        while (got < want) {
            size_t r = fread(b->data + got, 1, want - got, fp);
            if (r == 0)
                break;
            got += (uint32_t)r;
        }
        if (ferror(fp)) {
            clearerr(fp);
            pyl_error(vm, EXC_IO, "read failed");
        }
        b->len = got;
        return v_ptrv(b);
    }
    // 文本默认 UTF-8（open 把 'utf-8' 归一为 enc=null）或显式 UTF-8 别名：全量直读进 Str，
    // 省 StrBuf 二次拷贝；默认路径保持原有不校验/容错口径，显式 UTF-8 非法时回退 codec。
    const bool text_utf8_default = !f->binary && f->enc == nullptr;
    const bool text_utf8_enc = !f->binary && f->enc && pyl_enc_is_utf8(f->enc);
    if (n < 0 && (text_utf8_default || text_utf8_enc) && fsize >= 0 && (uint64_t)fsize <= 0x7FFFFFFFull &&
        sb.len == 0) {
        uint32_t want = (uint32_t)fsize;
        Str *s = pyl_str_alloc(vm, want, true);
        uint32_t got = 0;
        while (got < want) {
            size_t r = fread(s->data + got, 1, want - got, fp);
            if (r == 0)
                break;
            got += (uint32_t)r;
        }
        if (ferror(fp)) {
            clearerr(fp);
            pyl_error(vm, EXC_IO, "read failed");
        }
        bool ascii = str_bytes_are_ascii(s->data, got);
        if (got != want) { // 短读：码点槽需按实际 len 重新置 0（分配时清零位置按 want 计）
            uint32_t zero = 0;
            memcpy(s->data + got + 1, &zero, sizeof(zero));
        }
        if (text_utf8_default)
            return v_ptrv(pyl_str_finalize(vm, s, got, ascii, 0));
        if (ascii || ::pyl::simd::validate_utf8(s->data, got))
            return v_ptrv(pyl_str_finalize(vm, s, got, ascii, 0));
        return v_ptrv(pyl_codec_decode(vm, (const uint8_t *)s->data, got, f->enc, f->errs));
    }
    if (n < 0 && fsize > 0 && (uint64_t)fsize <= 0x7FFFFFFFull)
        sb.need(vm, (uint32_t)fsize);
    if (n < 0) { // 全量
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), fp)) > 0)
            sb.put(vm, buf, (uint32_t)r);
    } else {
        while (n > 0) {
            size_t want = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf);
            size_t r = fread(buf, 1, want, fp);
            if (r == 0)
                break;
            sb.put(vm, buf, (uint32_t)r);
            n -= (int64_t)r;
        }
    }
    if (ferror(fp)) {
        clearerr(fp);
        pyl_error(vm, EXC_IO, "read failed");
    }
    if (f->binary) {
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return v_ptrv(b);
    }
    Str *eff = file_text_encoding(vm, f, fp);
    if (eff) {
        Str *s = pyl_codec_decode(vm, (const uint8_t *)sb.p, sb.len, eff, f->errs);
        sb.free_buf(vm);
        return v_ptrv(s);
    }
    return v_ptrv(sb.finish(vm, false));
}
Value m_file_readline(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    Value line = file_readline_value(vm, f); // binary → bytes / EOF → UNDEF
    if (line == VAL_UNDEF) {
        if (f->binary)
            return v_ptrv(pyl_new_bytes(vm, "", 0));
        return v_ptrv(pyl_str_new(vm, "", 0, false));
    }
    return line;
}
Value m_file_readlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_readable(vm, f);
    List *out = pyl_new_list(vm);
    Value line;
    while ((line = file_readline_value(vm, f)) != VAL_UNDEF)
        list_push(vm, out, line);
    return v_ptrv(out);
}
static int file_seek64(FILE *fp, int64_t off, int whence);
// 写/截断前丢弃预读缓冲，并把底层流位置退回到逻辑位置（r+ 读写交错正确性）。
static void file_rbuf_sync(File *f, FILE *fp) {
    if (!f->rbuf_on || f->rbuf_len <= f->rbuf_pos)
        return;
    int64_t pending = (int64_t)(f->rbuf_len - f->rbuf_pos);
    f->rbuf_len = f->rbuf_pos = 0;
    (void)file_seek64(fp, -pending, SEEK_CUR);
}
Value m_file_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "write");
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "file not writable");
    Value dv = MARG(1);
    FILE *fp = file_stream(vm, f);
    file_rbuf_sync(f, fp); // 读预读残留会让写入落在逻辑位置之后
    if (v_is_byteslike(dv)) {
        size_t w = file_write_checked(vm, fp, v_bl_data(dv), v_bl_len(dv));
        return pyl_int(vm, (int64_t)w);
    }
    {
        const uint8_t *p = nullptr; // R12
        uint32_t n;
        if (pyl_buffer_view(vm, dv, &p, &n)) {
            size_t w = file_write_checked(vm, fp, p, n);
            return pyl_int(vm, (int64_t)w);
        }
    }
    Str *s = pyl_strvalue(vm, dv);
    f = as_file(vm, MSELF); // __str__ 可重入搬迁：重取当前 self
    file_check_open(vm, f);
    fp = file_stream(vm, f);
    file_rbuf_sync(f, fp); // __str__ 重入期间文件可能被 seek/read，重新同步一次
    Str *eff = file_text_encoding(vm, f, fp);
    if (eff) {
        // UTF-8/ASCII(纯 ASCII 源) 直写：str 内部即目标字节，免整串 Bytes 拷贝；
        // 其它编码/错误处理仍走 codec。
        if (pyl_enc_is_utf8(eff) ||
            (pyl_enc_is_ascii(eff) && (s->h.marked & GC_ASCII))) {
            size_t w = file_write_checked(vm, fp, s->data, s->len);
            return pyl_int(vm, (int64_t)w);
        }
        // 构造窗：__str__ 产物 s 无根跨 encode 分配窗——钉住
        Bytes *b = pyl_codec_encode(vm, s, eff, f->errs); // 建议整文件单次 write，文档化差异
        size_t w2 = file_write_checked(vm, fp, b->data, b->len);
        return pyl_int(vm, (int64_t)w2);
    }
    size_t w = file_write_checked(vm, fp, s->data, s->len);
    return pyl_int(vm, (int64_t)w);
}
Value m_file_writelines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "writelines");
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "file not writable");
    // 常见形态 list/tuple[str] + UTF-8/纯 ASCII：一次批量编码进连续缓冲再单次 fwrite，
    // 免逐行 pyl_codec_encode 临时 Bytes 与逐行 fwrite。
    Str *fenc = file_text_encoding(vm, f, file_stream(vm, f));
    if (!f->binary &&
        (!fenc || pyl_enc_is_utf8(fenc) || pyl_enc_is_ascii(fenc))) {
        const bool ascii_enc = fenc && pyl_enc_is_ascii(fenc) && !pyl_enc_is_utf8(fenc);
        Value seq = MARG(1);
        if (v_is_ptr(seq) && (v_ptr(seq)->tt == T_LIST || v_ptr(seq)->tt == T_TUPLE)) {
            const bool is_list = v_ptr(seq)->tt == T_LIST;
            uint32_t cnt = is_list ? ((List *)v_ptr(seq))->size : ((Tuple *)v_ptr(seq))->len;
            uint64_t total = 0;
            bool ok = true;
            for (uint32_t i = 0; i < cnt; i++) {
                Value it = is_list ? ((List *)v_ptr(seq))->items[i] : ((Tuple *)v_ptr(seq))->items[i];
                if (!(v_is_ptr(it) && v_ptr(it)->tt == T_STR)) {
                    ok = false;
                    break;
                }
                Str *st = (Str *)v_ptr(it);
                if (ascii_enc && !(st->h.marked & GC_ASCII)) {
                    ok = false;
                    break;
                }
                total += st->len;
                if (total > 0x7FFFFFFFull) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                if (total == 0)
                    return VAL_NONE;
                std::string buf;
                buf.resize((size_t)total);
                char *w = &buf[0];
                for (uint32_t i = 0; i < cnt; i++) {
                    Str *st = (Str *)v_ptr(is_list ? ((List *)v_ptr(seq))->items[i]
                                                   : ((Tuple *)v_ptr(seq))->items[i]);
                    if (st->len) {
                        memcpy(w, st->data, st->len);
                        w += st->len;
                    }
                }
                file_check_open(vm, f);
                FILE *fp = file_stream(vm, f);
                file_rbuf_sync(f, fp);
                file_write_checked(vm, fp, buf.data(), buf.size());
                return VAL_NONE;
            }
        }
    }
    IterGuard ig(vm, MARG(1)); // L3：fresh T_ITER/元素跨 pyl_strvalue（__str__ 重入）双根
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        if (v_is_byteslike(out)) {
            file_check_open(vm, f);
            FILE *fp = file_stream(vm, f);
            file_rbuf_sync(f, fp);
            file_write_checked(vm, fp, v_bl_data(out), v_bl_len(out));
            continue;
        }
        Str *s = pyl_strvalue(vm, out);
        f = as_file(vm, MSELF); // __str__ 可重入搬迁：重取当前 self
        file_check_open(vm, f);
        FILE *fp = file_stream(vm, f);
        file_rbuf_sync(f, fp); // 同 write：__str__ 期间可能发生 seek/read
        Str *eff = file_text_encoding(vm, f, fp);
        if (eff) {
            Bytes *b = pyl_codec_encode(vm, s, eff, f->errs);
            file_write_checked(vm, fp, b->data, b->len);
        } else {
            file_write_checked(vm, fp, s->data, s->len);
        }
    }
    return VAL_NONE;
}
Value m_file_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    if (f->std)
        return VAL_NONE;
    if (!f->closed && f->fp) {
        fclose(f->fp);
        f->fp = nullptr;
        f->closed = 1;
    }
    return VAL_NONE;
}
Value m_file_flush(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    errno = 0;
    if (fflush(file_stream(vm, f)) != 0) {
        if (errno)
            pyl_os_error(vm, errno);
        pyl_error(vm, EXC_IO, "flush failed");
    }
    return VAL_NONE;
}
// P1：Windows LLP64 的 long 是 32 位
static int file_seek64(FILE *fp, int64_t off, int whence) {
#ifdef _WIN32
    return _fseeki64(fp, off, whence);
#else
    return fseeko(fp, (off_t)off, whence);
#endif
}
static int64_t file_tell64(FILE *fp) {
#ifdef _WIN32
    return _ftelli64(fp);
#else
    return (int64_t)ftello(fp);
#endif
}
Value m_file_seek(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "seek");
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    int64_t off, whence = 0;
    if (!v_as_int64(vm, MARG(1), &off))
        pyl_error(vm, EXC_TYPE, "seek offset must be int");
    if (MNARG(2) && !v_as_int64(vm, MARG(2), &whence))
        pyl_error(vm, EXC_TYPE, "seek whence must be int");
    if (whence < 0 || whence > 2)
        pyl_error(vm, EXC_VALUE, "invalid whence");
    f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *fp = file_stream(vm, f);
    if (f->rbuf_on) {
        // 软件缓冲协同——SEEK_CUR 须从逻辑位置起算（底层流位置在块读之后，未消费量先行扣减）；SEEK_SET/END
        // 是绝对寻位，直接丢弃缓冲
        if (whence == 1 && f->rbuf_len > f->rbuf_pos)
            off -= (int64_t)(f->rbuf_len - f->rbuf_pos);
        f->rbuf_len = f->rbuf_pos = 0;
    }
    if (file_seek64(fp, off, (int)whence) != 0)
        pyl_os_error(vm, errno);
    return pyl_int(vm, file_tell64(fp));
}
Value m_file_tell(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    // 软件缓冲里的未消费量不属于逻辑位置（二进制：字节精确）——扣减
    int64_t pending = (f->rbuf_on && f->rbuf_len > f->rbuf_pos) ? (int64_t)(f->rbuf_len - f->rbuf_pos) : 0;
    int64_t pos = file_tell64(file_stream(vm, f));
    if (pos < 0)
        pyl_os_error(vm, errno);
    return pyl_int(vm, pos - pending);
}
Value m_file_enter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return MSELF;
}
Value m_file_exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_file_close(vm, args_base, nargs, Handle<Dict>());
}

// ---------------- v0.12：IOBase 方法补全 ----
Value m_file_fileno(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
    if (!s)
        pyl_error(vm, EXC_IO, "fileno: no underlying stream");
#ifdef _WIN32
    return pyl_int(vm, (int64_t)_fileno(s));
#else
    return pyl_int(vm, (int64_t)fileno(s));
#endif
}
Value m_file_readable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return file_is_readable(f) ? VAL_TRUE : VAL_FALSE;
}
Value m_file_writable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return f->writable ? VAL_TRUE : VAL_FALSE;
}
Value m_file_seekable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    return (f->fp != nullptr) ? VAL_TRUE : VAL_FALSE; // std 流（fp 恒空）不可 seek
}
Value m_file_isatty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
#ifdef _WIN32
    return (s && _isatty(_fileno(s))) ? VAL_TRUE : VAL_FALSE;
#else
    return (s && isatty(fileno(s))) ? VAL_TRUE : VAL_FALSE;
#endif

}
Value m_file_truncate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    File *f = as_file(vm, MSELF);
    file_check_open(vm, f);
    if (!f->writable)
        pyl_error(vm, EXC_IO, "truncate: file not writable");
    int64_t sz = 0;
    bool has_sz = false;
    if (MNARG(1) && !v_is_none(MARG(1))) {
        if (!v_as_int64(vm, MARG(1), &sz))
            pyl_error(vm, EXC_TYPE, "truncate size must be int");
        has_sz = true;
    }
    f = as_file(vm, MSELF);
    file_check_open(vm, f);
    FILE *s = file_stream(vm, f);
    if (!s)
        pyl_error(vm, EXC_IO, "truncate: no underlying stream");
    file_rbuf_sync(f, s); // 缺省大小必须取逻辑位置，而非预读后的底层位置
    fflush(s);
    if (!has_sz)
        sz = file_tell64(s); // 缺省=当前位置（64 位：见 file_seek64 注）
    if (sz < 0)
        pyl_error(vm, EXC_VALUE, "negative truncate size");
#ifdef _WIN32
    if (_chsize_s(_fileno(s), sz) != 0)
#else
    if (ftruncate(fileno(s), (off_t)sz) != 0)
#endif
        pyl_os_error(vm, errno);
    return pyl_int(vm, sz);
}


} // namespace pyl
