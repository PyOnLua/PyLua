import re

# 反向引用
print(re.findall(r'(\w+) \1', 'go go stop stop go'))
print(re.sub(r'(\w+) \1', r'\1', 'go go stop stop'))
print(re.match(r'(a)(b)\2\1', 'abba').group())
print(re.match(r'(a+)\1', 'aaaa').group())
print(re.match(r'(a)|\1(b)', 'b') is None or re.match(r'(a)|\1(b)', 'b').groups())
# 命名组
m = re.search(r'(?P<year>\d{4})-(?P<mo>\d{2})', 'date 2026-11-19')
print(m.group('year'), m.group('mo'), m.group(0))
print(m.groupdict())
print(m.group('year', 'mo'))
print(re.match(r'(?P<x>a)(?P=x)', 'aa').group())
pat = re.compile(r'(?P<a>x)|(?P<b>y)')
print(sorted(pat.groupindex.items()))
m2 = re.match(r'(?P<w>hello)(?:\s+(?P<w2>world))?', 'hello world')
print(m2.group('w'), m2.group('w2'), m2.groupdict())
# 前后顾
print(re.findall(r'\w+(?=,)', 'a,b,c'))
print(re.findall(r'(?!bad)\bw+', 'bad good'))
print(re.findall(r'(?<=\$)\d+', '$5 $10 x3'))
print(re.findall(r'(?<!\$)\b\d+', '$5 10'))
print(re.match(r'\d+(?=%)', '50% x').group())
print(re.match(r'foo(?=bar)', 'foobar').group())
print(re.match(r'foo(?!bar)', 'foobaz').group())
print(re.findall(r'(?<=\d{3})[a-z]+', '123abc 45de'))
print(re.findall(r'\w+(?<!ing)\b', 'running walking go'))
m3 = re.search(r'(?=(\d+))\w+', 'abc123')
print(m3.group(1))
# 内联标志
print(re.match(r'(?i)abc', 'ABC').group())
try:
    re.compile(r'a(?i)b')
    print('no-error')
except re.error:
    print('mid-pattern global rejected')
print(re.match(r'x(?i:abc)y', 'xABCy').group())
print(re.match(r'x(?i:abc)y', 'xabcy').group())
print(re.match(r'(?s)a.b', 'a\nb').group())
print(re.findall(r'(?im)^b', 'a\nb'))
try:
    print(re.match(r'(?:(?i)ab)c', 'ABc').group())
except re.error:
    print('in-group global rejected')
print(re.match(r'(?i)[a-z]+', 'AbC').group())
print(re.findall(r'(?i)cat', 'Cat CAT cat'))
try:
    re.compile(r'(?i)(?m)A')
    print('chained global accepted')
except re.error:
    print('chained global rejected')
