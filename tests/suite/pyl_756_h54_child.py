import gc


class Weird(ValueError):
    def __str__(self):
        gc.collect()
        junk = ['x' * 32 for _ in range(200)]
        return 'moved'


try:
    raise KeyError('inner')
except KeyError as x:
    e = Weird('outer')
    e.__cause__ = x
    raise e
