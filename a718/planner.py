import hashlib
import shutil
import subprocess
from pathlib import Path

def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()

manifest = Path('a559/SHA256').read_text().splitlines()
driver = Path('a675/driver')
assert sha(driver) == Path('a653/restore').read_text().split()[0]
print('driver', sha(driver), flush=True)
for history in ('inter', 'sorted'):
    src = Path(f'a559/{history}4096u0.native')
    trial = Path(f'a718/{history}.trial')
    original = sha(src)
    assert f'{original}  ./{src.name}' in manifest
    free = shutil.disk_usage('.').free
    assert free >= (26 << 20) + src.stat().st_size, free
    with src.open('rb') as source, trial.open('xb') as target:
        shutil.copyfileobj(source, target)
    try:
        for query in (
            'EXPLAIN MATCH (a:N)-[e:E]->(b:N) WHERE e.i>=3 AND e.i<3 RETURN COUNT(*),MAX(e.i)',
            'PROFILE MATCH (a:N)-[e:E]->(b:N) WHERE e.i>=3 AND e.i<3 RETURN COUNT(*),MAX(e.i)',
            'EXPLAIN MATCH (a:N)-[e:E]->(b:N) WHERE e.i>=2 AND e.i<3 RETURN COUNT(*),MAX(e.i)',
            'PROFILE MATCH (a:N)-[e:E]->(b:N) WHERE e.i>=2 AND e.i<3 RETURN COUNT(*),MAX(e.i)',
        ):
            stat = trial.stat()
            print(history, query, 'before', stat.st_size, stat.st_blocks * 512, flush=True)
            result = subprocess.run([str(driver), str(trial), 'q', query, '1'],
                                    capture_output=True, text=True, timeout=20)
            stat = trial.stat()
            print(result.returncode, repr(result.stdout), repr(result.stderr),
                  'after', stat.st_size, stat.st_blocks * 512, 'sha_unchanged', sha(trial) == original, flush=True)
            assert shutil.disk_usage('.').free >= 24 << 20
        assert sha(src) == original
    finally:
        # Only remove this invocation's independently created scratch file.
        if sha(trial) == original:
            trial.unlink()
        else:
            print('changed scratch retained', trial, sha(trial), flush=True)
