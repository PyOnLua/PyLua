# -*- coding: utf-8 -*-
# 其他标准库模块对比用例（functools / operator / string / textwrap / difflib / urllib.parse /
# ipaddress / fnmatch / shlex / configparser / tomllib / hmac / binascii / uuid / gzip /
# pathlib / posixpath / pprint / colorsys / quopri / email / html / math）。
#
# 约定同 core：make(n, inner) -> fn()；fn 重复 inner 遍负载并返回两侧可比的整数校验和。
from bench_kit import S, rints, txt


# ================================ functools / operator ================================

def _functools_reduce(n, inner):
    from functools import reduce
    import operator
    src = list(range(n))
    add = operator.add
    def fn():
        acc = 0
        for _ in range(inner):
            acc += reduce(add, src, 0) & 0xFFFFFFFF
        return acc & 0xFFFFFFFF
    return fn


def _functools_cmpkey(n, inner):
    from functools import cmp_to_key
    src = rints(n)
    def _cmp(a, b):
        return (a > b) - (a < b)
    key = cmp_to_key(_cmp)
    def fn():
        acc = 0
        for _ in range(inner):
            l = sorted(src, key=key)
            acc += l[0] + l[-1]
        return acc & 0xFFFFFFFF
    return fn


S('functools.reduce', 'functools', _functools_reduce, (100, 10000, 100000))
S('functools.cmp_to_key', 'functools', _functools_cmpkey, (100, 1000))


def _operator_add(n, inner):
    import operator
    add = operator.add
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += add(i, i + 1)
        return acc & 0xFFFFFFFF
    return fn


def _operator_itemgetter(n, inner):
    import operator
    get = operator.itemgetter(1, 0)
    pairs = [(i, i * 3) for i in range(512)]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                t = get(pairs[i & 511])
                acc += t[0] + t[1]
        return acc & 0xFFFFFFFF
    return fn


S('operator.add', 'operator', _operator_add, (10000, 100000))
S('operator.itemgetter', 'operator', _operator_itemgetter, (10000, 100000))


# ================================ string / textwrap ================================

def _string_template(n, inner):
    from string import Template
    t = Template('name=$name value=$value')
    kw = {'name': 'bench', 'value': str(42)}
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(t.substitute(kw))
        return acc & 0xFFFFFFFF
    return fn


def _string_capwords(n, inner):
    from string import capwords
    s = '  hello   world  foo_bar  '
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(capwords(s))
        return acc & 0xFFFFFFFF
    return fn


S('string.template', 'string', _string_template, (1000, 10000))
S('string.capwords', 'string', _string_capwords, (10000, 100000))


def _textwrap(n, inner, fill):
    from textwrap import wrap, fill as fill_fn
    text = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            if fill:
                acc += len(fill_fn(text, width=70))
            else:
                acc += len(wrap(text, width=70))
        return acc & 0xFFFFFFFF
    return fn


S('textwrap.wrap', 'textwrap', lambda n, k: _textwrap(n, k, False), (1000, 10000))
S('textwrap.fill', 'textwrap', lambda n, k: _textwrap(n, k, True), (1000, 10000))


# ================================ difflib ================================

def _difflib_ratio(n, inner):
    from difflib import SequenceMatcher
    a = txt(n)
    b = a[:n // 2] + 'XYZ' + a[n // 2:]
    def fn():
        acc = 0
        for _ in range(inner):
            r = SequenceMatcher(None, a, b).ratio()
            acc += int(r * 1000000)
        return acc
    return fn


S('difflib.ratio', 'difflib', _difflib_ratio, (200, 2000))


# ================================ urllib.parse ================================

_URLS = [
    'https://user:pass@example.com:8443/a/b/c?x=1&y=hello%20world#frag',
    'http://example.org/path/to/file.html?q=test&n=2',
    'ftp://ftp.example.net/pub/file.tar.gz',
    'https://example.com/',
]


def _urllib_urlparse(n, inner):
    import urllib.parse as up
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                p = up.urlparse(_URLS[i & 3])
                acc += len(p.scheme) + len(p.netloc) + len(p.path) + len(p.query) + len(p.fragment)
        return acc & 0xFFFFFFFF
    return fn


def _urllib_urlencode(n, inner):
    import urllib.parse as up
    params = [('a', '1'), ('b', 'x y'), ('c', 'a=b'), ('d', '&/=')]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(up.urlencode(params))
        return acc & 0xFFFFFFFF
    return fn


def _urllib_quote(n, inner):
    import urllib.parse as up
    s = 'hello world/a?b=c&d=e'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                q = up.quote(s, safe='')
                acc += len(q) + len(up.unquote(q))
        return acc & 0xFFFFFFFF
    return fn


def _urllib_parse_qs(n, inner):
    import urllib.parse as up
    q = 'a=1&a=2&b=x%20y&c=3'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                d = up.parse_qs(q)
                acc += len(d) + len(d.get('a', ())) + len(d.get('b', ()))
        return acc & 0xFFFFFFFF
    return fn


S('urllib.parse.urlparse', 'urllib.parse', _urllib_urlparse, (10000, 100000))
S('urllib.parse.urlencode', 'urllib.parse', _urllib_urlencode, (10000, 100000))
S('urllib.parse.quote', 'urllib.parse', _urllib_quote, (10000, 100000))
S('urllib.parse.parse_qs', 'urllib.parse', _urllib_parse_qs, (10000, 100000))


# ================================ ipaddress ================================

def _ipaddress_parse(n, inner):
    import ipaddress
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                a = ipaddress.ip_address('192.168.%d.%d' % ((i >> 8) & 255, i & 255))
                acc += len(str(a))
        return acc & 0xFFFFFFFF
    return fn


def _ipaddress_contains(n, inner):
    import ipaddress
    net = ipaddress.ip_network('10.0.0.0/8')
    addrs = [ipaddress.ip_address('10.%d.%d.%d' % (i & 255, (i * 7) & 255, (i * 13) & 255))
             for i in range(256)]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += 1 if addrs[i & 255] in net else 0
        return acc & 0xFFFFFFFF
    return fn


S('ipaddress.parse', 'ipaddress', _ipaddress_parse, (10000, 100000))
S('ipaddress.contains', 'ipaddress', _ipaddress_contains, (10000, 100000))


# ================================ fnmatch / shlex ================================

def _fnmatch(n, inner):
    from fnmatch import fnmatchcase
    names = ['foo_%d.txt' % i for i in range(64)]
    pats = ['foo_*.txt', '*.py', 'foo_?.txt', 'foo_1?.txt']
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += 1 if fnmatchcase(names[i & 63], pats[i & 3]) else 0
        return acc & 0xFFFFFFFF
    return fn


S('fnmatch.fnmatchcase', 'fnmatch', _fnmatch, (10000, 100000))


def _shlex_split(n, inner):
    import shlex
    s = "cmd --flag 'hello world' \"a b\" x=1 y='z'"
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(shlex.split(s))
        return acc & 0xFFFFFFFF
    return fn


S('shlex.split', 'shlex', _shlex_split, (10000, 100000))


# ================================ configparser / tomllib ================================

_CFG = """[DEFAULT]
name = default
[server]
host = localhost
port = 8080
flag = yes
paths = %(name)s/x
[client]
host = 127.0.0.1
port = 9090
"""


def _configparser_read(n, inner):
    import configparser
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                cp = configparser.ConfigParser()
                cp.read_string(_CFG)
                acc += len(cp.sections()) + len(cp.defaults()) + len(cp.options('server'))
        return acc & 0xFFFFFFFF
    return fn


def _configparser_get(n, inner):
    import configparser
    cp = configparser.ConfigParser()
    cp.read_string(_CFG)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(cp.get('server', 'host')) + cp.getint('server', 'port') + len(cp.get('server', 'paths'))
        return acc & 0xFFFFFFFF
    return fn


S('configparser.read_string', 'configparser', _configparser_read, (100, 1000))
S('configparser.get', 'configparser', _configparser_get, (10000, 100000))


_TOML = '''title = "TOML"
[owner]
name = "Tom"
dob = 1979-05-27T07:32:00Z
[database]
ports = [8000, 8001, 8002]
enabled = true
ratio = 1.5
data = { x = 1, y = [1, 2] }
[[products]]
name = "Hammer"
[[products]]
name = "Nail"
desc = """multi
line"""
s = 'C:\\path'
'''


def _tomllib_loads(n, inner):
    import tomllib
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                d = tomllib.loads(_TOML)
                acc += len(d) + len(d['database']['ports']) + len(d['products']) + int(d['database']['ratio'] * 10)
        return acc & 0xFFFFFFFF
    return fn


S('tomllib.loads', 'tomllib', _tomllib_loads, (100, 1000))


# ================================ hmac / binascii ================================

def _hmac_sha256(n, inner):
    import hmac
    import hashlib
    data = txt(n).encode('utf-8')
    key = b'benchmark-secret-key'
    def fn():
        acc = 0
        for _ in range(inner):
            h = hmac.new(key, data, hashlib.sha256).hexdigest()
            acc += ord(h[0]) + len(h)
        return acc & 0xFFFFFFFF
    return fn


S('hmac.sha256', 'hmac', _hmac_sha256, (1000, 100000))


def _binascii(n, inner, kind):
    import binascii
    data = txt(n).encode('utf-8')
    hx = binascii.hexlify(data)
    b64 = binascii.b2a_base64(data)
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                acc += len(binascii.hexlify(data))
            elif kind == 1:
                acc += len(binascii.unhexlify(hx))
            else:
                acc += len(binascii.a2b_base64(b64))
        return acc & 0xFFFFFFFF
    return fn


S('binascii.hexlify', 'binascii', lambda n, k: _binascii(n, k, 0), (1000, 100000))
S('binascii.unhexlify', 'binascii', lambda n, k: _binascii(n, k, 1), (1000, 100000))
S('binascii.a2b_base64', 'binascii', lambda n, k: _binascii(n, k, 2), (1000, 100000))


# ================================ uuid / gzip ================================

def _uuid5(n, inner):
    import uuid
    ns = uuid.NAMESPACE_DNS
    names = ['host%d.example.com' % i for i in range(64)]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                u = uuid.uuid5(ns, names[i & 63])
                acc += u.bytes[0] + len(str(u))
        return acc & 0xFFFFFFFF
    return fn


def _uuid_parse(n, inner):
    import uuid
    h = '12345678-1234-5678-1234-567812345678'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                u = uuid.UUID(h)
                acc += u.bytes[0] + len(u.hex)
        return acc & 0xFFFFFFFF
    return fn


S('uuid.uuid5', 'uuid', _uuid5, (1000, 10000))
S('uuid.parse', 'uuid', _uuid_parse, (10000, 100000))


def _gzip_op(n, inner, comp):
    import gzip
    data = txt(n).encode('utf-8')
    packed = gzip.compress(data, compresslevel=6)
    def fn():
        acc = 0
        for _ in range(inner):
            if comp:
                c = gzip.compress(data, compresslevel=6)
                acc += 1 if c else 0
            else:
                acc += len(gzip.decompress(packed))
        return acc & 0xFFFFFFFF
    return fn


S('gzip.compress', 'gzip', lambda n, k: _gzip_op(n, k, True), (1000, 100000))
S('gzip.decompress', 'gzip', lambda n, k: _gzip_op(n, k, False), (1000, 100000))


# ================================ pathlib / posixpath ================================

def _pathlib_pure(n, inner):
    from pathlib import PurePosixPath
    paths = ['/usr/local/lib/python3.15/site-packages/foo.py',
             'relative/dir/archive.tar.gz',
             'a/b/c/d/e/f/g.txt',
             '/x/y/z/../z/.hidden']
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                p = PurePosixPath(paths[i & 3])
                acc += len(p.parts) + len(p.name) + len(p.suffix) + len(p.stem) + len(str(p))
        return acc & 0xFFFFFFFF
    return fn


def _posixpath_norm(n, inner):
    import posixpath
    p = '/a/b/../c/./d//e'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(posixpath.normpath(p))
        return acc & 0xFFFFFFFF
    return fn


S('pathlib.pure_ops', 'pathlib/posixpath', _pathlib_pure, (10000, 100000))
S('posixpath.normpath', 'pathlib/posixpath', _posixpath_norm, (10000, 100000))


# ================================ pprint / colorsys / quopri ================================

def _pprint(n, inner):
    import pprint
    data = [{'id': i, 'name': 'name%d' % i, 'score': i * 0.25, 'ok': i % 2 == 0}
            for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(pprint.pformat(data, width=80))
        return acc & 0xFFFFFFFF
    return fn


S('pprint.pformat', 'pprint', _pprint, (100, 1000))


def _colorsys(n, inner):
    import colorsys
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                h = (i % 100) / 100.0
                r, g, b = colorsys.hsv_to_rgb(h, 0.5, 0.8)
                h2, s2, v2 = colorsys.rgb_to_hsv(r, g, b)
                acc += int(h2 * 1000) + int(s2 * 1000) + int(v2 * 1000)
        return acc & 0xFFFFFFFF
    return fn


S('colorsys.hsv_rgb', 'colorsys', _colorsys, (10000, 100000))


def _quopri(n, inner, dec):
    import quopri
    data = txt(n).encode('utf-8')
    enc = quopri.encodestring(data)
    def fn():
        acc = 0
        for _ in range(inner):
            if dec:
                acc += len(quopri.decodestring(enc))
            else:
                acc += len(quopri.encodestring(data))
        return acc & 0xFFFFFFFF
    return fn


S('quopri.encode', 'quopri', lambda n, k: _quopri(n, k, False), (1000, 100000))
S('quopri.decode', 'quopri', lambda n, k: _quopri(n, k, True), (1000, 100000))


# ================================ email / html / math ================================

def _email_parseaddr(n, inner):
    from email.utils import parseaddr
    addrs = ['A B <a@example.com>', 'plain@example.org', '"Doe, John" <john.doe@sub.example.net>']
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                name, addr = parseaddr(addrs[i % 3])
                acc += len(name) + len(addr)
        return acc & 0xFFFFFFFF
    return fn


def _email_parser(n, inner):
    from email.parser import Parser
    raw = 'Subject: hello\r\nFrom: A <a@example.com>\r\nTo: b@example.com\r\n\r\nbody text\r\n'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                p = Parser().parsestr(raw)
                acc += len(str(p['Subject'])) + len(p.get_payload())
        return acc & 0xFFFFFFFF
    return fn


S('email.parseaddr', 'email', _email_parseaddr, (10000, 100000))
S('email.parser', 'email', _email_parser, (1000,))


def _html_escape(n, inner):
    import html
    s = '<a href="x&y">hello</a>'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                e = html.escape(s)
                acc += len(e) + len(html.unescape(e))
        return acc & 0xFFFFFFFF
    return fn


S('html.escape', 'html', _html_escape, (10000, 100000))


def _math_op(n, inner, kind):
    import math
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    acc += math.gcd(i, 12345)
            elif kind == 1:
                for i in range(n):
                    acc += math.isqrt(i * 10007 + 12345)
            elif kind == 2:
                for i in range(n):
                    acc += math.factorial(50) % 1000000007
            else:
                for i in range(n):
                    acc += math.comb(50, i % 51) % 1000003
        return acc & 0xFFFFFFFF
    return fn


S('math.gcd', 'math', lambda n, k: _math_op(n, k, 0), (10000, 100000))
S('math.isqrt', 'math', lambda n, k: _math_op(n, k, 1), (10000, 100000))
S('math.factorial', 'math', lambda n, k: _math_op(n, k, 2), (10000, 100000))
S('math.comb', 'math', lambda n, k: _math_op(n, k, 3), (10000, 100000))


# ================================ sqlite3（内存库 CRUD） ================================

def _sqlite3_crud(n, inner):
    import sqlite3
    def fn():
        acc = 0
        for _ in range(inner):
            con = sqlite3.connect(':memory:')
            cur = con.cursor()
            cur.execute('create table t(id integer primary key, v integer)')
            for i in range(n):
                cur.execute('insert into t(v) values (?)', (i,))
            cur.execute('select sum(v) from t')
            acc += cur.fetchone()[0]
            cur.close()
            con.close()
        return acc & 0xFFFFFFFF
    return fn


S('sqlite3.memory_crud', 'sqlite3', _sqlite3_crud, (100, 1000))
