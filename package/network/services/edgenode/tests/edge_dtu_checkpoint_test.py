"""模拟 tmpfs 丢失、删除最后一个通道、损坏文件及磁盘写入失败。"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

fixture = sys.argv[1]
with tempfile.TemporaryDirectory(prefix='edgenode-dtu-') as directory:
    root = Path(directory)
    def run(action, revision, expected=0):
        result = subprocess.run([fixture, action, str(revision)], cwd=root, timeout=10)
        if result.returncode != expected:
            raise AssertionError((action, revision, result.returncode, expected))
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
    active.rename(previous)
    active.write_bytes(b'not a directory')
    run('ack', 4)
    assert active.is_dir() and not previous.exists()

    # Fail at the final publication, after all checkpoint bytes can be written.
    checkpoint.mkdir(parents=True)
    run('reject', 5)
    run('read', 4)
    run('retry_publish', 6)
    run('read', 6)
    # A non-directory root cannot be probed for checkpoint.pending. Do not
    # remove it on transient flash failure or follow a link into another tree.
    shutil.rmtree(active)
    active.write_bytes(b'bad root')
    run('emfile', 0)
    assert active.read_bytes() == b'bad root'
    run('ack', 6)
    assert not active.exists()
    unrelated = root / 'other'
    unrelated.mkdir()
    (unrelated / 'data').write_bytes(b'keep')
    active.symlink_to(unrelated, target_is_directory=True)
    run('ack', 6)
    assert (unrelated / 'data').read_bytes() == b'keep' and not active.is_symlink()
    shutil.rmtree(root / 'spool')
    run('read', 6)

    # The process dies after promoting a complete tmpfs snapshot. Losing the
    # supervisor too must not turn a replayed commit into an ACK.
    run('write', 7)
    old_commit = (active / 'commit.pb').read_bytes()
    run('interrupt', 8, 74)
    new_commit = (active / 'commit.pb').read_bytes()
    assert new_commit != old_commit
    for fault in ('emfile', 'enomem', 'rollback_failure'):
        run(fault, 0)
        assert (active / 'commit.pb').read_bytes() == new_commit
        assert (previous / 'commit.pb').read_bytes() == old_commit
    run('rolled_back', 7)
    assert (active / 'commit.pb').read_bytes() == old_commit and not previous.exists()
    run('write', 8)
    run('ack', 8)
    shutil.rmtree(root / 'spool')
    run('ack', 8)

    # An empty replacement still has to publish the old platform's checkpoint.
    run('write', 9)
    run('interrupt_empty', 10, 74)
    run('rolled_back', 9)
    run('published', 10, 74)
    run('ack', 10)
    assert not previous.exists()
    shutil.rmtree(root / 'spool')
    run('ack', 10)

    # First DTU: no pre-existing checkpoint, no previous tmpfs directory.
    shutil.rmtree(root / 'checkpoints')
    run('interrupt', 11, 74)
    run('rolled_back', 0)
    run('write', 11)
    shutil.rmtree(root / 'checkpoints')
    for source in (active, previous):
        if source == previous:
            active.rename(previous)
        for fault in ('emfile', 'enomem'):
            run(fault, 0)
            assert (source / 'commit.pb').is_file()
        run('read', 11)

    # A deployed snapshot need not carry the new pending indicator. A valid
    # older checkpoint still decides the transaction, not the tmpfs rename.
    run('write', 12)
    run('interrupt', 13, 74)
    (active / 'checkpoint.pending').unlink()
    run('rolled_back', 12)
    run('ack', 12)

    # First DTU added to a legacy tmpfs-only platform, with no flash file.
    shutil.rmtree(root / 'spool')
    shutil.rmtree(root / 'checkpoints')
    run('empty', 14)
    run('interrupt', 15, 74)
    (active / 'checkpoint.pending').unlink()
    run('rolled_back', 14)
    run('write', 15)
    shutil.rmtree(root / 'spool')
    run('ack', 15)

    # The checkpoint was published, pending cleared, then cleanup of the
    # predecessor stopped midway. A later flash failure must not lose active.
    run('write', 16)
    committed = (active / 'commit.pb').read_bytes()
    for damaged in (False, True):
        previous.mkdir()
        (previous / 'begin.pb').write_bytes((active / 'begin.pb').read_bytes())
        if damaged:
            checkpoint.write_bytes(b'corrupt')
        else:
            checkpoint.unlink()
        run('ack', 16)
        assert not previous.exists() and (active / 'commit.pb').read_bytes() == committed
    # An explicit pending marker still wins over an unusable predecessor.
    run('interrupt', 17, 74)
    (previous / 'commit.pb').unlink()
    run('rolled_back', 0)
    assert not active.exists()
print('PASS config validation, cross-media recovery, transient failures, rollback and replay')
