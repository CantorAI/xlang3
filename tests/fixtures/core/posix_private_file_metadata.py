"""Real owner/mode metadata used by private durable storage; no host emulation."""
import os
import stat
import tempfile
from pathlib import Path

if os.name == 'posix':
    import ctypes
    libc = ctypes.CDLL(None, use_errno=True)
    libc.link.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
    libc.chown.argtypes = [ctypes.c_char_p, ctypes.c_uint, ctypes.c_uint]
    with tempfile.TemporaryDirectory() as temporary:
        base = Path(temporary)
        previous = os.umask(0o022)
        try:
            private = base / 'private'
            private.mkdir(mode=0o700)
            normal = base / 'normal'
            normal.mkdir(mode=0o777)
        finally:
            os.umask(previous)
        assert stat.S_IMODE(private.stat().st_mode) == 0o700
        assert stat.S_IMODE(normal.stat().st_mode) == 0o755
        assert private.stat().st_uid == os.geteuid()
        assert private.stat().st_gid == os.getegid()
        private.chmod(0o750)
        assert stat.S_IMODE(private.lstat().st_mode) == 0o750
        private.chmod(0o700)

        path = private / 'record'
        fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
        try:
            os.write(fd, b'private record')
            a, b, c = path.stat(), path.lstat(), os.fstat(fd)
            assert tuple(a) == tuple(b) == tuple(c)
            assert stat.S_IMODE(c.st_mode) == 0o600
            assert c.st_uid == os.geteuid() and c.st_gid == os.getegid()
            assert c.st_ino > 0 and c.st_dev > 0 and c.st_nlink == 1
            assert c.st_size == 14
            assert a.st_mtime_ns == b.st_mtime_ns == c.st_mtime_ns
            assert os.stat(fd) == c
        finally:
            os.close(fd)

        alias = private / 'alias'
        assert libc.link(os.fsencode(path), os.fsencode(alias)) == 0
        assert alias.stat().st_ino == path.stat().st_ino
        assert path.stat().st_nlink == 2
        link = private / 'symlink'
        os.symlink(path, link)
        assert link.stat() == path.stat()
        assert stat.S_ISLNK(link.lstat().st_mode)
        assert link.lstat() == os.stat(link, follow_symlinks=False)
        dangling = private / 'dangling'
        os.symlink(private / 'missing', dangling)
        assert stat.S_ISLNK(dangling.lstat().st_mode)
        try:
            dangling.stat()
        except FileNotFoundError as error:
            assert error.errno == 2 and error.filename == str(dangling)
        else:
            raise AssertionError('Missing symlink target was accepted')
        with os.scandir(private) as entries:
            for entry in entries:
                assert entry.stat(follow_symlinks=False) == os.lstat(entry.path)
                assert entry.inode() == os.lstat(entry.path).st_ino
        for target in [private, base / 'absent' / 'child']:
            try:
                target.mkdir(mode=0o700)
            except (FileExistsError, FileNotFoundError) as error:
                assert error.filename == str(target)
            else:
                raise AssertionError('Invalid mkdir succeeded')

        read_fd, write_fd = os.pipe()
        try:
            assert stat.S_ISFIFO(os.fstat(read_fd).st_mode)
            assert stat.S_ISFIFO(os.fstat(write_fd).st_mode)
        finally:
            os.close(read_fd)
            os.close(write_fd)

        if os.geteuid() == 0:
            try:
                assert libc.chown(os.fsencode(path), 65534, 65533) == 0
                assert path.stat().st_uid == path.lstat().st_uid == 65534
                assert path.stat().st_gid == path.lstat().st_gid == 65533
                fd = os.open(path, os.O_RDONLY)
                try:
                    assert os.fstat(fd).st_uid == 65534 and os.fstat(fd).st_gid == 65533
                finally:
                    os.close(fd)
            finally:
                assert libc.chown(os.fsencode(path), os.geteuid(), os.getegid()) == 0

print('native POSIX private file metadata passed')
