#!/usr/bin/env python3
import sys

src, dst = sys.argv[1], sys.argv[2]
prefix = sys.argv[3] if len(sys.argv) > 3 else 'UI_HTML'
data = open(src, 'rb').read()
with open(dst, 'w') as f:
    f.write('/* auto-generated from %s — do not edit */\n' % src)
    f.write('#include <stddef.h>\n')
    f.write('const unsigned char %s_DATA[] = {\n' % prefix)
    for i in range(0, len(data), 20):
        chunk = data[i:i+20]
        f.write('  ' + ','.join(str(b) for b in chunk) + ',\n')
    f.write('  0\n};\n')
    f.write('const unsigned int %s_LEN = %du;\n' % (prefix, len(data)))
print('embedded %s: %d bytes -> %s' % (src, len(data), dst))
