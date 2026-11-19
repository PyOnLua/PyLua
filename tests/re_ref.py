import re
cases = [
  (r'(\w+)-(\d+)', 'item-42 rest'),
  (r'\d+', 'a1b22c333'),
  (r'a{2,3}', 'a aa aaa aaaa'),
  (r'a+?', 'aaa'),
  (r'[^aeiou]+', 'abcdefgh'),
  (r'\bcat\b', 'cat catalog concat'),
  (r'x*', 'xxyx'),
  (r'(a|b)+', 'abba cd'),
  (r'^\s*#\s*(.*)$', '# comment here'),
  (r'(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})', 'ip 192.168.1.100 end'),
  (r'[A-Z][a-z]*', 'Hello World FOO'),
  (r'a.c', 'abc a\nc axc'),
  (r'colou?r', 'color colour'),
  (r'(\w+) (\w+)', 'hello world foo bar'),
]
for pat, s in cases:
    try:
        f = re.findall(pat, s)
    except Exception as e:
        f = 'ERR:%s' % e
    try:
        sub = re.sub(pat, r'<\g<0>>', s) if '(' not in pat else re.sub(pat, r'<\1>', s)
    except Exception as e:
        sub = 'ERR:%s' % e
    print(f, '|', sub, '|', bool(re.search(pat, s)))
print(re.split(r'(\d)', 'a1b2c'))
print(re.split(r'[,;\s]+', 'a, b;; c  d'))
print(re.match(r'(\d+)(?:x(\d+))?', '12x34').groups())
print(re.search(r'(a)(b)?', 'a').groups())
print(re.match('a', 'A', re.I).group())
print(re.sub(r'\bcat\b', 'dog', 'cat catalog concat.'))
print(re.escape('a.b*c'))
