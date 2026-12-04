#!/usr/bin/env python3
"""Bounded CLI regression checks with isolated config/state and ephemeral ports."""
import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--binary', required=True, type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve()
    with tempfile.TemporaryDirectory(prefix='literouter-cli-smoke-') as temporary:
        root = Path(temporary)
        config = root / 'fresh' / 'config.json'
        env = os.environ.copy() | {'LITEROUTER_CONFIG': str(config),
            'LITEROUTER_STATE_DIR': str(root / 'state'), 'LITEROUTER_LANG': 'en'}
        for key in ['LITEROUTER_WEB_DIR', 'LITEROUTER_PROXY', 'HTTPS_PROXY', 'https_proxy',
                    'HTTP_PROXY', 'http_proxy', 'NO_PROXY', 'no_proxy']:
            env.pop(key, None)

        def run(*arguments, input=None, code=0):
            # Literal bytes keep CRLF literal on Windows too; text-mode pipes
            # would translate the test's \r\n into \r\r\n before the CLI sees it.
            reply = subprocess.run([str(binary), *arguments], env=env,
                                   input=input.encode('utf-8') if input is not None else None,
                                   capture_output=True, timeout=20)
            assert reply.returncode == code, (arguments, reply.returncode, reply.stderr.decode('utf-8'))
            return reply.stdout.decode('utf-8')

        print('version:', run('--version').strip())
        run('serve', '--check', '--port', '0')
        run('serve', '--print-config', '--port', '0')
        assert not config.exists(), 'read-only serve checks wrote a config'
        process = None
        with (root / 'serve.log').open('wb') as log:
            try:
                process = subprocess.Popen([str(binary), 'serve', '--port', '0', '--quiet', '--no-persist'],
                                           env=env, stdout=log, stderr=log)
                port = None
                for _ in range(120):
                    assert process.poll() is None, (root / 'serve.log').read_text(encoding='utf-8')
                    records = list((root / 'state').glob('literouter-*.pid'))
                    if records:
                        port = json.loads(records[0].read_text(encoding='utf-8'))['port']
                        break
                    time.sleep(0.05)
                assert port and port != 8787, 'ephemeral listener never started'
                assert config.is_file(), 'first serve did not create its configuration'
                seed = json.loads(config.read_text(encoding='utf-8'))
                assert seed['server']['port'] == 8787, 'one-off CLI override was persisted'
                # Save port 0 in this isolated file to exercise management discovery.
                seed['server']['port'] = 0
                config.write_text(json.dumps(seed), encoding='utf-8')
                snapshot = json.loads(run('status', '--json'))
                assert snapshot['reachable'] and snapshot['port'] == port, snapshot
                assert snapshot['config_writable'], 'new configuration is incorrectly read-only'
                run('logs', '--json')
                run('explain', 'gpt-4o', '--json')
                before = hashlib.sha256(config.read_bytes()).hexdigest()
                parsed = json.loads(run('config', 'load', '-', '--dry-run', '--json',
                    input='{"schema":3,"providers":[],"routes":[]}'))
                assert parsed['ok'] and hashlib.sha256(config.read_bytes()).hexdigest() == before
                run('providers', 'add', 'stdin-check', '--base-url', 'http://127.0.0.1:9',
                    '--key-stdin', input='fake-only-key\r\n')
                providers = json.loads(config.read_text(encoding='utf-8'))['providers']
                assert next(item['api_key'] for item in providers if item['id'] == 'stdin-check') == 'fake-only-key'
                example = Path(__file__).resolve().parents[1] / 'examples' / 'plugins' / 'example-provider'
                market = json.loads(run('--json', 'plugin', 'market'))
                assert any(item['id'] == 'model-map' for item in market['entries']), market
                if any(item['id'] == 'example-provider' for item in market['entries']):
                    installed = json.loads(run('--json', 'plugin', 'install', 'example-provider'))
                    assert installed['installed'] == 'example-provider', installed
                else:
                    run('plugin', 'add', str(example))
                    run('--json', 'plugin', 'reload')
                installed = json.loads(run('--json', 'plugin', 'on', 'example-provider'))
                assert installed['supported'], installed
                plugin = next(item for item in installed['plugins'] if item['id'] == 'example-provider')
                assert not plugin['error'] and plugin['providers'][0]['key'] == 'example-provider/demo', plugin
                run('providers', 'add', 'preset-check', '--from-plugin', 'example-provider/demo',
                    '--base-url', 'http://127.0.0.1:9', '--key-env', 'EXAMPLE_TEST_KEY')
                providers = json.loads(config.read_text(encoding='utf-8'))['providers']
                preset = next(item for item in providers if item['id'] == 'preset-check')
                assert preset['protocol'] == 'plugin:js-example-provider' and preset['models'] == ['demo'], preset
                assert preset['base_url'] == 'http://127.0.0.1:9' and preset['api_key'] == '${EXAMPLE_TEST_KEY}', preset
                run('providers', 'add', 'missing-preset', '--from-plugin', 'example-provider/missing', code=3)
                removed = json.loads(run('--json', 'plugin', 'remove', 'example-provider'))
                assert not removed['cleanup_pending'] and not any(item['id'] == 'example-provider' for item in removed['plugins']), removed
                assert not (config.parent / 'plugins' / 'example-provider').exists()
                connection = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
                connection.request('POST', '/__literouter/shutdown')
                response = connection.getresponse()
                assert response.status == 200
                response.read()
                connection.close()
                assert process.wait(timeout=10) == 0
                run('status', '--json', code=4)
                # A corrupt file is never overwritten by startup.
                config.write_text('{broken')
                run('serve', '--port', '0', code=3)
                assert config.read_text() == '{broken'
                print('CLI first-run, dynamic-port, provider presets, key preservation and shutdown: PASS')
            finally:
                if process is not None and process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)


if __name__ == '__main__':
    main()
