import os

names = ('getuid', 'geteuid', 'getgid', 'getegid')
if os.name == 'posix':
    import ctypes
    import posix
    library = ctypes.CDLL(None)
    for name in names:
        native = getattr(library, name)
        native.argtypes = []
        native.restype = ctypes.c_uint
        getter = getattr(os, name)
        value = getter()
        assert type(value) is int and value >= 0
        assert value == native() == getattr(posix, name)()
        try:
            getter(1)
        except TypeError:
            pass
        else:
            raise AssertionError(name + ' accepted an argument')
        try:
            getter(unexpected=True)
        except TypeError:
            pass
        else:
            raise AssertionError(name + ' accepted a keyword')
    # A separate root fixture process can verify effective IDs are read live,
    # independently of real IDs. Never change the invoking process or a host.
    if os.getuid() == os.geteuid() == 0:
        effective_gid = os.getegid()
        library.setegid.argtypes = [ctypes.c_uint]
        library.setegid.restype = ctypes.c_int
        library.seteuid.argtypes = [ctypes.c_uint]
        library.seteuid.restype = ctypes.c_int
        try:
            assert library.setegid(65534) == 0
            assert os.getegid() == 65534 and os.getgid() == library.getgid()
            assert library.seteuid(65534) == 0
            assert os.getuid() == 0 and os.geteuid() == 65534
        finally:
            assert library.seteuid(0) == 0
            assert library.setegid(effective_gid) == 0
        assert os.geteuid() == 0 and os.getegid() == effective_gid
else:
    for name in names:
        assert not hasattr(os, name)
print('native POSIX process identities passed')
