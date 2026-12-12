import math

cases = ('0', '-0', '+0x0p999999999999999999999', '1', '1.5', '.8', 'A.B',
         '0X1.FP+3', ' \t-0x1.8p+1\r\n', '0x1.fffffffffffffp1023',
         '0x1p-1074', '0x1p-1075', '0x1.0000000000001p-1075',
         '-0x1p-999999999999999999999', '0x1.00000000000008p0',
         '0x1.00000000000018p0', 'inf', '-INFINITY', 'NaN', '-nan')
for text in cases:
    value = float.fromhex(text)
    if math.isnan(value):
        print('nan', math.copysign(1.0, value))
    elif math.isinf(value):
        print('infinity', math.copysign(1.0, value))
    else:
        print(value.as_integer_ratio(), math.copysign(1.0, value))

for text in ('', ' ', '+', '0x', '.', '0xp0', '1p', '1p+', '1_0', 'nan(x)',
             '0x1.0junk', '1 2', '0x1p1024'):
    try:
        float.fromhex(text)
    except Exception as error:
        print(type(error).__name__)
for value in (1, None, b'1'):
    try:
        float.fromhex(value)
    except Exception as error:
        print(type(error).__name__)
try:
    float.fromhex(string='1')
except Exception as error:
    print(type(error).__name__)

class Text(str):
    def __str__(self):
        raise RuntimeError('fromhex must read the stored Unicode text')
print(float.fromhex(Text('1.8')))

class Number(float):
    pass
number = Number.fromhex('1.8')
print(type(number).__name__, float(number))

saved = float.fromhex
import builtins
original = builtins.float
builtins.float = int
try:
    print(saved('1.8'))
finally:
    builtins.float = original
print('FLOAT_FROMHEX_READY')
