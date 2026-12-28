import ctypes, struct, sys
from ctypes import wintypes as w
ico, exe = open(sys.argv[1], 'rb').read(), sys.argv[2]
k = ctypes.WinDLL('kernel32', use_last_error=True)
k.BeginUpdateResourceW.restype = w.HANDLE
k.UpdateResourceW.argtypes = [w.HANDLE, ctypes.c_void_p, ctypes.c_void_p, w.WORD, ctypes.c_char_p, w.DWORD]
k.EndUpdateResourceW.argtypes = [w.HANDLE, w.BOOL]
count = struct.unpack_from('<H', ico, 4)[0]
h = k.BeginUpdateResourceW(exe, False)
if not h: sys.exit('open failed %d' % ctypes.get_last_error())
group = struct.pack('<HHH', 0, 1, count)
for i in range(count):
    e = ico[6 + 16 * i:22 + 16 * i]
    size, off = struct.unpack_from('<II', e, 8)
    assert k.UpdateResourceW(h, 3, i + 1, 1033, ico[off:off + size], size)   # RT_ICON
    group += e[:12] + struct.pack('<H', i + 1)
assert k.UpdateResourceW(h, 14, 1, 1033, group, len(group))                  # RT_GROUP_ICON
if not k.EndUpdateResourceW(h, False): sys.exit('write failed %d' % ctypes.get_last_error())
print('icon set', count, 'sizes')
