# tools/wasm-binary-wast.py <module.wasm> <out.wast> name=arg=kind=expected ...
# A wast script that loads a binary module and asserts each export's
# result for one i32 argument (tests/wasm-jit/kernels.c).
import sys
data = open(sys.argv[1], 'rb').read()
out = ['(module binary "' + ''.join('\\%02x' % b for b in data) + '")']
for spec in sys.argv[3:]:
    name, arg, kind, value = spec.split('=')
    out.append('(assert_return (invoke "%s" (i32.const %s)) (%s.const %s))' % (name, arg, kind, value))
open(sys.argv[2], 'w').write('\n'.join(out) + '\n')
