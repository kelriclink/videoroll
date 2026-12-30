"""Compare projected request bytes and SHA-256 offline with the Rust request type."""
import hashlib
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
C = ROOT / 'backend/c'
SOURCE = (ROOT / 'rust/src/social_publish.rs').read_text()
START = SOURCE.rindex('#[derive', 0, SOURCE.index('struct PublishAllRequest {'))
ORACLE = '''
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::HashMap;
use std::io::{self, BufRead};
''' + SOURCE[START:SOURCE.index('fn batch_platforms(', START)] + '''
fn main() {
    for line in io::stdin().lock().lines() {
        let value = serde_json::from_str::<PublishAllRequest>(&line.unwrap())
            .and_then(serde_json::to_value);
        match value {
            Ok(v) => println!("{}", serde_json::to_string(&v).unwrap()),
            Err(e) if e.is_data() => println!("422"),
            Err(_) => println!("400"),
        }
    }
}
'''


def cases():
    yield '{}'
    yield '{"meta":{"x":-0,"x":0,"v":"-0","中文":1.25}}'
    yield '{"meta":{"x":1e400,"x":1}}'
    yield '{"account_id":1}'
    yield '{"platforms":[],"platforms":[]}'
    yield '[null,["douyin"],{},null,null,null,null,{"x":-0}]'
    yield '{"platform_meta":{"douyin":{"x":-0}},"video_parts":[1.5,0.000001]}'
    tokens = ['0', '-0', '0.0', '-0.0', '1.25', '-0.03125', '1e3', '1e-5', '1e-6',
              '1e15', '1e16', '5e-324', '-1e-324', '1e308', '1e309', '1.7976931348623157e308',
              '-9223372036854775808', '-9223372036854775809', '18446744073709551615',
              '18446744073709551616', '1.000000000000000111022302462515654',
              '0e9999999999', '-1e-9999999999', '1e9999999999', '1e', '01', 'NaN']
    rng = random.Random(20261228)
    for _ in range(4096):
        sign = rng.choice(('', '-'))
        whole = rng.randrange(10 ** rng.randint(1, 28))
        tail = rng.randrange(10 ** rng.randint(1, 30))
        tokens.append(f'{sign}{whole}.{tail}e{rng.randint(-350, 310):+d}')
    for token in tokens:
        yield '{"platform_options":{"douyin":{"x":' + token + '}}}'
    # Keep these arrays finite so an overflow cannot hide a difference in
    # the preceding or following elements of the serialized request.
    rng = random.Random(48)
    for _ in range(512):
        values = (f'{rng.randrange(-10**19, 10**19)}e{rng.randrange(-340, 289)}'
                  for _ in range(128))
        yield '{"meta":[' + ','.join(values) + ']}'


def main():
    serde = Path(os.environ['VIDEOROLL_SERDE_RLIB']).resolve()
    json = Path(os.environ['VIDEOROLL_SERDE_JSON_RLIB']).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        c, rust = Path(tmp) / 'c', Path(tmp) / 'rust'
        subprocess.run(['rustc', '--edition=2021', '-', '-L', f'dependency={json.parent}',
                        f'--extern=serde={serde}', f'--extern=serde_json={json}', '-o', rust],
                       input=ORACLE.encode(), check=True)
        subprocess.run(['cc', '-std=c17', '-O2', '-ffunction-sections', '-fdata-sections',
                        '-Wl,--gc-sections', '-Iinclude', '-Ithird_party/yyjson/src',
                        'tests/publish_all_fingerprint.c', 'src/services/publish_all_guard.c',
                        'src/infra/json.c', 'src/app/error.c', 'src/infra/crypto/openssl.c',
                        'third_party/yyjson/src/yyjson.c', '-lcrypto', '-o', c], cwd=C, check=True)
        rows = list(cases())
        data = ('\n'.join(rows) + '\n').encode()
        expected, actual = [subprocess.check_output([binary], input=data, timeout=30).splitlines()
                            for binary in (rust, c)]
        assert len(expected) == len(actual) == len(rows)
        for row, ref, result in zip(rows, expected, actual):
            if ref.startswith(b'{'):
                ref = hashlib.sha256(ref).hexdigest().encode() + b'\t' + ref
            assert result == ref, (row, ref, result)
        print(f'PASS {len(rows)} Rust/C publish_all projections, canonical bytes and fingerprints')


if __name__ == '__main__':
    main()
