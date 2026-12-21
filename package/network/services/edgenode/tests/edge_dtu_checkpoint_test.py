"""模拟 tmpfs 丢失、删除最后一个通道、损坏文件及磁盘写入失败。"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

fixture = sys.argv[1]
with tempfile.TemporaryDirectory(prefix='edgenode-dtu-') as directory:
    root = Path(directory)
    def run(action, revision):
        subprocess.run([fixture, action, str(revision)], cwd=root, check=True, timeout=10)
    run('write', 1)
    shutil.rmtree(root / 'spool')
    run('read', 1)
    run('empty', 2)
    shutil.rmtree(root / 'spool')
    run('read', 2)
    checkpoint = next((root / 'checkpoints').iterdir())
    saved = checkpoint.read_bytes()
    for invalid in (b'corrupt', saved[:-1], saved + b'trailing', saved[:-1] + bytes([saved[-1] ^ 1])):
        checkpoint.write_bytes(invalid)
        shutil.rmtree(root / 'spool')
        run('read', 0)
    checkpoint.unlink()
    (root / 'checkpoints').rmdir()
    (root / 'checkpoints').write_text('blocks directory creation')
    run('reject', 3)
    run('read', 0)
    run('retry', 4)
    shutil.rmtree(root / 'checkpoints')
    run('read', 4)

    # An interrupted tmpfs promotion must not destroy the previous snapshot.
    platform = next((root / 'spool').iterdir())
    active, previous = platform / 'active', platform / 'active.previous'
    active.rename(previous)
    run('read', 4)
    active.rename(previous)
    active.mkdir()
    (active / 'begin.pb').write_bytes(b'broken replacement')
    run('read', 4)

    # Fail at the final publication, after all checkpoint bytes can be written.
    checkpoint.mkdir(parents=True)
    run('reject', 5)
    run('read', 4)
    run('retry_publish', 6)
    run('read', 6)
    shutil.rmtree(root / 'spool')
    run('read', 6)
print('PASS config validation, checkpoint reboot, empty replacement, corruption, rollback and retry')
