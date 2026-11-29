#!/usr/bin/env python3
"""Check actual native devtmpfs inode lifecycle as original udev requires."""
import os
import stat
directory="/dev/char"
assert os.path.isdir(directory)
tmp=f"{directory}/.naseed-udev-link-{os.getpid()}"
published=tmp+"-published"
try:
    os.symlink("../input/event0",tmp)
    before=os.lstat(tmp)
    assert stat.S_ISLNK(before.st_mode)
    os.rename(tmp,published)
    after=os.lstat(published)
    assert before.st_ino==after.st_ino, "rename changed inode identity"
    assert os.readlink(published)=="../input/event0"
    assert os.path.exists(published), "symlink target failed to resolve"
    os.unlink(published)
    assert not os.path.lexists(published)
    print("NASEED_REAL_DEVTMPFS_CHAR_RENAME_PASS",flush=True)
finally:
    for p in (tmp,published):
        if os.path.lexists(p):
            os.unlink(p)
