"""Offline regression tests for native lifecycle and rootfs operations."""
import hashlib
import http.server
import importlib.util
import io
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tarfile
import tempfile
import threading
import unittest

REPO = Path(__file__).resolve().parents[1]
AXON = REPO / 'axon'


class SystemTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='axon-system-')
        self.addCleanup(self.temp.cleanup)
        self.base = Path(self.temp.name)
        self.root = self.base / 'root'
        self.root.mkdir()
        self.sync = self.root / 'var/lib/axon/sync'
        self.cache = self.root / 'var/cache/axon/pkg'
        self.sync.mkdir(parents=True)
        self.cache.mkdir(parents=True)
        self.conf = self.base / 'axon.conf'
        self.conf.write_text('[fixture]\nServer = file:///unused\n')
        self.manifest = self.sync / 'fixture.txt'
        self.manifest.touch()
        self.env = {**os.environ, 'AXON_CONF': str(self.conf), 'NO_COLOR': '1'}
        self.env.pop('AXON_SYNC_PATH', None)

    def run_axon(self, *args, success=True):
        result = subprocess.run([str(AXON), '--root', str(self.root), *map(str, args)],
                                env=self.env, text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def write(self, name, data, mode=0o644):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data)
        path.chmod(mode)
        return path

    def shell(self):
        # Use the host's trusted bash and the shared libraries named by its loader.
        paths = ['/bin/bash']
        output = subprocess.check_output(['ldd', '/bin/bash'], text=True)
        paths += re.findall(r'(/[^\s()]+)', output)
        for item in paths:
            source = Path(item)
            destination = self.root / item.lstrip('/')
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)

    def package(self, name, files=None, depends='', version='1.0'):
        archive = self.cache / (name + '.tar')
        with tarfile.open(archive, 'w') as tar:
            for path, data in (files or {}).items():
                entry = tarfile.TarInfo(path)
                payload = data.encode()
                entry.size = len(payload)
                entry.mode = 0o755 if path.startswith(('usr/bin/', 'bin/')) else 0o644
                tar.addfile(entry, io.BytesIO(payload))
        with self.manifest.open('a') as stream:
            stream.write(f'{name}|{version}|{archive.stat().st_size}|https://invalid.example/{archive.name}|fixture|{depends}\n')

    def hook(self, name, phase, command, targets='Target = lifecycle-app', kind='Package', extra=''):
        self.write('usr/share/libalpm/hooks/' + name,
                   f'[Trigger]\nOperation = Install\nType = {kind}\n{targets}\n'
                   f'[Action]\nWhen = {phase}\nExec = {command}\n{extra}\n')

    def test_scriptlets_and_hooks_really_run_in_target(self):
        self.shell()
        self.hook('01-pre.hook', 'PreTransaction', "/bin/bash -c 'printf hook-pre\\n >> /events'")
        # The overridden packaged hook would abort; /dev/null must mask it.
        self.hook('02-disabled.hook', 'PreTransaction', '/bin/bash -c "exit 9"', extra='AbortOnFail')
        disabled = self.root / 'etc/pacman.d/hooks/02-disabled.hook'
        disabled.parent.mkdir(parents=True)
        disabled.symlink_to('/dev/null')
        self.hook('90-post.hook', 'PostTransaction',
                  '''/bin/bash -c 'while IFS= read -r line; do printf "path:%s\\n" "$line" >> /events; done' ''',
                  targets='Target = usr/share/*\nTarget = !usr/share/skip*', kind='Path', extra='NeedsTargets')
        script = '''pre_install() { printf 'pre:%s\\n' "$1" >> /events; }
post_install() { printf 'post:%s\\n' "$1" >> /events; }
'''
        self.package('lifecycle-app', {'.INSTALL': script, 'usr/share/keep': 'yes', 'usr/share/skip-this': 'no'})
        self.run_axon('get', '--noconfirm', '--keep-cache', 'lifecycle-app')
        events = (self.root / 'events').read_text()
        self.assertIn('pre:1.0', events)
        self.assertIn('post:1.0', events)
        self.assertIn('path:usr/share/keep', events)
        self.assertNotIn('path:usr/share/skip-this', events)
        self.assertLess(events.index('hook-pre'), events.index('pre:1.0'))
        self.assertLess(events.index('post:1.0'), events.index('path:usr/share/keep'))

    def test_pre_hook_aborts_before_extraction(self):
        self.shell()
        self.hook('01-fail.hook', 'PreTransaction', '/bin/bash -c "exit 19"', extra='AbortOnFail')
        self.package('lifecycle-app', {'usr/share/no-write': 'no'})
        self.run_axon('get', '--noconfirm', 'lifecycle-app', success=False)
        self.assertFalse((self.root / 'usr/share/no-write').exists())
        self.assertFalse((self.root / 'var/lib/pacman/local/lifecycle-app-1.0').exists())

    def test_scriptlet_failure_propagates(self):
        self.shell()
        self.package('script-fails', {'.INSTALL': 'pre_install() { return 23; }\n', 'usr/share/no-write': 'no'})
        self.run_axon('get', '--noconfirm', 'script-fails', success=False)
        self.assertFalse((self.root / 'usr/share/no-write').exists())

    def test_post_hook_failure_reports_installed_state(self):
        self.shell()
        self.hook('99-fail.hook', 'PostTransaction', '/bin/bash -c "exit 17"')
        self.package('lifecycle-app', {'usr/share/installed-despite-post-failure': 'yes'})
        self.run_axon('get', '--noconfirm', 'lifecycle-app', success=False)
        self.assertTrue((self.root / 'usr/share/installed-despite-post-failure').exists())

    def test_incompatible_installed_dependency_fails_before_download(self):
        self.write('var/lib/pacman/local/library-1.0/desc', '%NAME%\nlibrary\n\n%VERSION%\n1.0\n')
        self.package('requires-new', {'usr/share/should-not-exist': 'no'}, depends='library>=2')
        result = self.run_axon('get', '--noconfirm', 'requires-new', success=False)
        self.assertIn('does not satisfy library>=2', result.stderr)
        self.assertFalse((self.root / 'usr/share/should-not-exist').exists())

    def test_new_dependency_versions_and_cycles(self):
        self.package('library', {'usr/share/library': 'ok'}, version='2.0')
        self.package('needs-new', {'usr/share/needs-new': 'ok'}, depends='library>=2')
        self.run_axon('get', '--noconfirm', '--keep-cache', 'needs-new')
        self.package('requires-3', {'usr/share/no-3': 'no'}, depends='library>=3')
        self.run_axon('get', '--noconfirm', 'requires-3', success=False)
        self.assertFalse((self.root / 'usr/share/no-3').exists())
        self.package('cycle-a', {'usr/share/cycle-a': 'ok'}, depends='cycle-b>=1')
        self.package('cycle-b', {'usr/share/cycle-b': 'ok'}, depends='cycle-a>=1')
        self.run_axon('get', '--noconfirm', 'cycle-a')

    def test_versioned_installed_virtual_provider(self):
        self.write('var/lib/pacman/local/provider-1/desc', '%NAME%\nprovider\n\n%VERSION%\n1\n\n%PROVIDES%\nvirtual=2\n')
        self.package('uses-virtual', {'usr/share/virtual-ok': 'ok'}, depends='virtual>=2')
        self.run_axon('get', '--noconfirm', 'uses-virtual')
        self.assertTrue((self.root / 'usr/share/virtual-ok').exists())

    def test_caches_execute_target_tools(self):
        self.shell()
        for name in ('ldconfig', 'fc-cache', 'gtk-update-icon-cache', 'glib-compile-schemas', 'update-mime-database'):
            self.write('usr/bin/' + name, '#!/bin/bash\nprintf "%s\\n" "$0 $*" >> /cache-events\n', 0o755)
        self.write('usr/share/icons/hicolor/index.theme', '[Icon Theme]\nName=hicolor\n')
        (self.root / 'usr/share/glib-2.0/schemas').mkdir(parents=True)
        (self.root / 'usr/share/mime').mkdir(parents=True)
        self.run_axon('cache')
        events = (self.root / 'cache-events').read_text()
        self.assertIn('gtk-update-icon-cache -f -t /usr/share/icons/hicolor', events)
        self.assertIn('glib-compile-schemas /usr/share/glib-2.0/schemas', events)
        self.assertIn('update-mime-database /usr/share/mime', events)

    def test_mime_database_auto_updated_on_install_and_remove(self):
        self.shell()
        self.write('usr/bin/update-mime-database', '#!/bin/bash\nprintf "%s\\n" "$0 $*" >> /mime-events\n', 0o755)
        (self.root / 'usr/share/mime').mkdir(parents=True, exist_ok=True)

        # 1. Package without mime files should NOT trigger update-mime-database
        self.package('plain-pkg', {'usr/share/plain-file': 'hello'})
        self.run_axon('get', '--noconfirm', 'plain-pkg')
        self.assertFalse((self.root / 'mime-events').exists())

        # 2. Package touching usr/share/mime/ SHOULD trigger update-mime-database
        self.package('mime-pkg', {'usr/share/mime/packages/custom.xml': '<mime-info/>'})
        self.run_axon('get', '--noconfirm', 'mime-pkg')
        self.assertTrue((self.root / 'mime-events').exists())
        events = (self.root / 'mime-events').read_text()
        self.assertIn('update-mime-database /usr/share/mime', events)

        # Clear events
        (self.root / 'mime-events').unlink()

        # 3. Removing plain-pkg should NOT trigger update-mime-database
        self.run_axon('rm', '--noconfirm', 'plain-pkg')
        self.assertFalse((self.root / 'mime-events').exists())

        # 4. Removing mime-pkg SHOULD trigger update-mime-database
        self.run_axon('rm', '--noconfirm', 'mime-pkg')
        self.assertTrue((self.root / 'mime-events').exists())
        events = (self.root / 'mime-events').read_text()
        self.assertIn('update-mime-database /usr/share/mime', events)

    def test_pacman_interoperability_and_file_ownership(self):
        # Create package with file
        self.package('cjson-demo', {'usr/lib/libcjson.so.1': 'cjson-binary-data'}, version='1.7.18')
        # Install via Axon
        self.run_axon('get', '--noconfirm', '--keep-cache', 'cjson-demo')
        target_file = self.root / 'usr/lib/libcjson.so.1'
        self.assertTrue(target_file.exists())
        self.assertEqual(target_file.read_text(), 'cjson-binary-data')

        # Pacman -Q query
        pacman_q = subprocess.run(['pacman', '--root', str(self.root), '-Q', 'cjson-demo'],
                                  capture_output=True, text=True)
        self.assertEqual(pacman_q.returncode, 0, pacman_q.stderr)
        self.assertIn('cjson-demo 1.7.18-1', pacman_q.stdout)

        # Pacman -Qo file ownership query
        pacman_qo = subprocess.run(['pacman', '--root', str(self.root), '-Qo', str(target_file)],
                                   capture_output=True, text=True)
        self.assertEqual(pacman_qo.returncode, 0, pacman_qo.stderr)
        self.assertIn('is owned by cjson-demo 1.7.18-1', pacman_qo.stdout)

        # Remove via Axon
        self.run_axon('rm', '--noconfirm', 'cjson-demo')
        self.assertFalse(target_file.exists())

        # Pacman -Q should now report package not found
        pacman_q_after = subprocess.run(['pacman', '--root', str(self.root), '-Q', 'cjson-demo'],
                                        capture_output=True, text=True)
        self.assertNotEqual(pacman_q_after.returncode, 0)

    def test_sync_retries_transient_manifest_failure(self):
        manifest = b'test|1.0|42|https://example.invalid/test.tar|fixture\n'
        manifest_responses = [503, 200, 404]

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == '/packages.txt':
                    status = manifest_responses.pop(0)
                    payload = manifest
                else:
                    status = 200
                    payload = b'database'
                self.send_response(status)
                self.end_headers()
                if status == 200:
                    self.wfile.write(payload)

            def log_message(self, format, *args):
                pass

        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        base_url = f'http://127.0.0.1:{server.server_address[1]}'
        self.conf.write_text(f'[fixture]\nServer = {base_url}/packages.txt\n')
        mirrors = self.base / 'mirrorlist'
        mirrors.write_text(f'Server = {base_url}/$repo\n')

        result = self.run_axon('sync', '--mirrorlist', mirrors)
        self.assertIn('Retrying fixture.txt (HTTP 503)', result.stderr)
        self.assertEqual(self.manifest.read_bytes(), manifest)

        result = self.run_axon('sync', '--mirrorlist', mirrors, success=False)
        self.assertIn('failed to download fixture.txt (HTTP 404)', result.stderr)
        self.assertNotIn('Retrying', result.stderr)
        self.assertEqual(self.manifest.read_bytes(), manifest)
        self.assertEqual(manifest_responses, [])

    def test_parallel_downloads(self):
        server_dir = self.base / 'http_server'
        server_dir.mkdir()

        for name, content in [('multi-a', 'data-a'), ('multi-b', 'data-b'), ('multi-c', 'data-c')]:
            archive = server_dir / f'{name}.tar'
            with tarfile.open(archive, 'w') as tar:
                payload = content.encode()
                entry = tarfile.TarInfo(f'usr/share/{name}')
                entry.size = len(payload)
                entry.mode = 0o644
                tar.addfile(entry, io.BytesIO(payload))

        requests = {name: [] for name in ('/multi-a.tar', '/multi-b.tar')}
        partial_size = 1024

        class QuietHandler(http.server.SimpleHTTPRequestHandler):
            def __init__(self, *args, **kwargs):
                super().__init__(*args, directory=str(server_dir), **kwargs)

            def do_GET(self):
                attempts = requests.get(self.path)
                if attempts is None:
                    return super().do_GET()

                attempts.append(self.headers.get('Range'))
                archive = (server_dir / self.path.removeprefix('/')).read_bytes()
                if len(attempts) == 1:
                    self.send_response(200)
                    self.send_header('Content-Length', str(len(archive)))
                    self.end_headers()
                    self.wfile.write(archive[:partial_size])
                elif self.path == '/multi-a.tar':
                    self.send_response(206)
                    self.send_header('Content-Range', f'bytes {partial_size}-{len(archive) - 1}/{len(archive)}')
                    self.send_header('Content-Length', str(len(archive) - partial_size))
                    self.end_headers()
                    self.wfile.write(archive[partial_size:])
                elif len(attempts) == 2:
                    self.send_error(416)
                else:
                    super().do_GET()

            def log_message(self, format, *args):
                pass

        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), QuietHandler)
        port = server.server_address[1]
        t = threading.Thread(target=server.serve_forever, daemon=True)
        t.start()
        try:
            for name in ['multi-a', 'multi-b', 'multi-c']:
                archive = server_dir / f'{name}.tar'
                with self.manifest.open('a') as stream:
                    stream.write(f'{name}|1.0|{archive.stat().st_size}|http://127.0.0.1:{port}/{archive.name}|fixture|\n')

            res = self.run_axon('get', '--noconfirm', '--parallel', '3', 'multi-a', 'multi-b', 'multi-c')
            self.assertIn('Retrieving 3 packages (3 concurrent downloads)...', res.stdout)
            self.assertEqual(requests['/multi-a.tar'], [None, f'bytes={partial_size}-'])
            self.assertEqual(requests['/multi-b.tar'], [None, f'bytes={partial_size}-', None])
            self.assertEqual((self.root / 'usr/share/multi-a').read_text(), 'data-a')
            self.assertEqual((self.root / 'usr/share/multi-b').read_text(), 'data-b')
            self.assertEqual((self.root / 'usr/share/multi-c').read_text(), 'data-c')
            self.assertTrue((self.root / 'var/lib/pacman/local/multi-a-1.0-1/desc').is_file())
            self.assertTrue((self.root / 'var/lib/pacman/local/multi-b-1.0-1/desc').is_file())
            self.assertTrue((self.root / 'var/lib/pacman/local/multi-c-1.0-1/desc').is_file())

            # Test ParallelDownloads loaded from axon.conf
            self.conf.write_text('[options]\nParallelDownloads = 2\n[fixture]\nServer = file:///unused\n')
            for name, content in [('multi-d', 'data-d'), ('multi-e', 'data-e')]:
                archive = server_dir / f'{name}.tar'
                with tarfile.open(archive, 'w') as tar:
                    payload = content.encode()
                    entry = tarfile.TarInfo(f'usr/share/{name}')
                    entry.size = len(payload)
                    entry.mode = 0o644
                    tar.addfile(entry, io.BytesIO(payload))
                with self.manifest.open('a') as stream:
                    stream.write(f'{name}|1.0|{archive.stat().st_size}|http://127.0.0.1:{port}/{archive.name}|fixture|\n')

            res2 = self.run_axon('get', '--noconfirm', 'multi-d', 'multi-e')
            self.assertIn('Retrieving 2 packages (2 concurrent downloads)...', res2.stdout)
            self.assertEqual((self.root / 'usr/share/multi-d').read_text(), 'data-d')
            self.assertEqual((self.root / 'usr/share/multi-e').read_text(), 'data-e')

            with self.manifest.open('a') as stream:
                stream.write(f'ascension-kernel|3.0|42|http://127.0.0.1:{port}/missing-kernel.tar|fixture|\n')
            missing = self.run_axon('get', '--noconfirm', 'ascension-kernel', success=False)
            self.assertIn('failed to download package archive for ascension-kernel: HTTP 404', missing.stderr)
            self.assertIn("run 'axon sync', then retry", missing.stderr)
        finally:
            server.shutdown()
            server.server_close()

    def test_ipv4_preference_falls_back_to_ipv6_only_server(self):
        server_dir = self.base / 'v6_server'
        server_dir.mkdir()
        archive = server_dir / 'v6-pkg.tar'
        with tarfile.open(archive, 'w') as tar:
            payload = b'ipv6-fallback'
            entry = tarfile.TarInfo('usr/share/v6-pkg')
            entry.size = len(payload)
            entry.mode = 0o644
            tar.addfile(entry, io.BytesIO(payload))
        archive_bytes = archive.read_bytes()

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header('Content-Length', str(len(archive_bytes)))
                self.end_headers()
                self.wfile.write(archive_bytes)

            def log_message(self, format, *args):
                pass

        class IPv6Server(http.server.ThreadingHTTPServer):
            address_family = socket.AF_INET6

        try:
            server = IPv6Server(('::1', 0), Handler)
        except OSError:
            self.skipTest('IPv6 loopback is unavailable')
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        port = server.server_address[1]

        # localhost has an IPv4 A record, so Axon first tries the preferred
        # IPv4 family and must retry dual-stack when only IPv6 is listening.
        with self.manifest.open('a') as stream:
            stream.write(f'v6-pkg|1.0|{archive.stat().st_size}|http://localhost:{port}/{archive.name}|fixture|\n')
        result = self.run_axon('get', '--noconfirm', '--keep-cache', 'v6-pkg')
        self.assertIn('using alternate address family', result.stdout)
        self.assertEqual((self.root / 'usr/share/v6-pkg').read_text(), 'ipv6-fallback')

    def test_manifest_empty_depends_sha256_verification(self):
        good_archive = self.cache / 'sha-ok.tar'
        with tarfile.open(good_archive, 'w') as tar:
            payload = b'valid-payload'
            entry = tarfile.TarInfo('usr/share/sha-ok')
            entry.size = len(payload)
            entry.mode = 0o644
            tar.addfile(entry, io.BytesIO(payload))
        good_sha = hashlib.sha256(good_archive.read_bytes()).hexdigest()

        bad_archive = self.cache / 'sha-bad.tar'
        with tarfile.open(bad_archive, 'w') as tar:
            payload = b'tampered-payload'
            entry = tarfile.TarInfo('usr/share/sha-bad')
            entry.size = len(payload)
            entry.mode = 0o644
            tar.addfile(entry, io.BytesIO(payload))
        wrong_sha = '0' * 64

        with self.manifest.open('a') as stream:
            stream.write(
                f'sha-ok|1.0|{good_archive.stat().st_size}|https://invalid.example/{good_archive.name}|fixture||{good_sha}\n'
            )
            stream.write(
                f'sha-bad|1.0|{bad_archive.stat().st_size}|https://invalid.example/{bad_archive.name}|fixture||{wrong_sha}\n'
            )

        self.run_axon('get', '--noconfirm', 'sha-ok')
        self.assertEqual((self.root / 'usr/share/sha-ok').read_text(), 'valid-payload')

        bad_res = self.run_axon('get', '--noconfirm', 'sha-bad', success=False)
        self.assertIn('SHA-256 checksum mismatch', bad_res.stderr)
        self.assertFalse((self.root / 'usr/share/sha-bad').exists())
        self.assertFalse(bad_archive.exists())

    def test_bulk_upgrade_preserves_exact_lookup_priority(self):
        def desc(name, version):
            return f'%NAME%\n{name}\n\n%VERSION%\n{version}\n'

        names = ('custom-first', 'core-first', 'missing')
        for name in names:
            self.write(f'var/lib/pacman/local/{name}-1-1/desc', desc(name, '1-1'))
        self.manifest.write_text('custom-first|2-1|1|file:///unused|fixture|\n')

        for repo, version, names_in_repo in (
            ('core', '3-1', names[:2]),
            ('extra', '4-1', names),
        ):
            with tarfile.open(self.sync / f'{repo}.db', 'w:gz') as tar:
                for name in names_in_repo:
                    payload = desc(name, version).encode()
                    directory = 'mismatched-4-1' if name == 'missing' else f'{name}-{version}'
                    entry = tarfile.TarInfo(f'{directory}/desc')
                    entry.size = len(payload)
                    tar.addfile(entry, io.BytesIO(payload))

        bulk = self.run_axon('upg', '--check').stdout
        self.assertIn('Total packages to upgrade: 2', bulk)
        for name, version, repo in (('custom-first', '2-1', 'fixture'), ('core-first', '3-1', 'core')):
            single = self.run_axon('upg', '--check', name).stdout
            expected = f'{name:<25} 1-1 -> {version} [{repo}]'
            self.assertIn(expected, bulk)
            self.assertIn(expected, single)
        self.assertNotIn('missing', bulk)

    def test_upgrade_conflict_with_another_package_aborts_before_extraction(self):
        own = 'usr/share/upgrade-own'
        foreign = 'usr/share/upgrade-foreign'
        safe = 'usr/share/upgrade-safe'
        self.package('collision-demo', {own: 'old own'})
        self.package('foreign-owner', {foreign: 'old foreign'})
        self.package('safe-demo', {safe: 'old safe'})
        self.run_axon('get', '--noconfirm', '--no-hooks', '--no-scriptlets',
                      'collision-demo', 'foreign-owner', 'safe-demo')

        self.manifest.write_text('')
        self.package('collision-demo', {own: 'new own', foreign: 'new foreign'}, version='2.0')
        self.package('safe-demo', {safe: 'new safe'}, version='2.0')
        result = self.run_axon('upg', '--noconfirm', '--no-hooks', '--no-scriptlets',
                               success=False)
        self.assertIn(f'{foreign} exists in filesystem (owned by foreign-owner-1.0-1)',
                      result.stderr)
        self.assertNotIn(f'{own} exists in filesystem', result.stderr)
        self.assertNotIn(f'{safe} exists in filesystem', result.stderr)
        for path, content in ((own, 'old own'), (foreign, 'old foreign'), (safe, 'old safe')):
            self.assertEqual((self.root / path).read_text(), content)

    def test_upgrade_replaces_files_cleans_old_db_and_runs_dual_trigger_hook(self):
        self.shell()
        self.write(
            'usr/share/libalpm/hooks/90-kernel-test.hook',
            '[Trigger]\nType = Path\nOperation = Install\nTarget = usr/lib/avoryos/kernel\n\n'
            '[Trigger]\nType = Path\nOperation = Upgrade\nTarget = usr/lib/avoryos/kernel\n\n'
            '[Action]\nWhen = PostTransaction\nExec = /bin/bash -c \'printf "hook:%s\\n" "$(</usr/lib/avoryos/kernel)" >> /events\'\n',
        )

        script = (
            'post_install() { printf "post_install:%s\\n" "$1" >> /events; }\n'
            'post_upgrade() { printf "post_upgrade:%s\\n" "$1" >> /events; }\n'
        )

        def write_pkg(ver, kernel_bytes, sha_override=None):
            archive = self.cache / f'kernel-demo-{ver}.tar'
            with tarfile.open(archive, 'w') as tar:
                for path, data in (
                    ('.INSTALL', script.encode()),
                    ('usr/lib/avoryos/kernel', kernel_bytes),
                ):
                    entry = tarfile.TarInfo(path)
                    entry.size = len(data)
                    entry.mode = 0o644
                    tar.addfile(entry, io.BytesIO(data))
            sha = sha_override or hashlib.sha256(archive.read_bytes()).hexdigest()
            self.manifest.write_text(
                f'kernel-demo|{ver}|{archive.stat().st_size}|https://invalid.example/{archive.name}|fixture||{sha}\n'
            )

        write_pkg('1.0.0', b'kernel-v1')
        self.run_axon('get', '--noconfirm', 'kernel-demo')
        self.assertEqual((self.root / 'usr/lib/avoryos/kernel').read_bytes(), b'kernel-v1')
        self.assertTrue((self.root / 'var/lib/pacman/local/kernel-demo-1.0.0-1/desc').is_file())
        events = (self.root / 'events').read_text()
        self.assertIn('post_install:1.0.0', events)
        self.assertIn('hook:kernel-v1', events)

        self.write(
            'usr/share/libalpm/hooks/10-before-kernel.hook',
            '[Trigger]\nType = Path\nOperation = Upgrade\nTarget = usr/lib/avoryos/kernel\n\n'
            '[Action]\nWhen = PreTransaction\nExec = /bin/bash -c \'printf "before:%s\\n" "$(</usr/lib/avoryos/kernel)" >> /events\'\n',
        )
        write_pkg('2.0.0', b'kernel-v2')
        chk = self.run_axon('upg', '--check', 'kernel-demo')
        self.assertIn('1.0.0-1 -> 2.0.0', chk.stdout)
        self.assertEqual((self.root / 'usr/lib/avoryos/kernel').read_bytes(), b'kernel-v1')

        self.run_axon('upg', '--noconfirm', 'kernel-demo')
        self.assertEqual((self.root / 'usr/lib/avoryos/kernel').read_bytes(), b'kernel-v2')
        self.assertFalse((self.root / 'var/lib/pacman/local/kernel-demo-1.0.0-1').exists())
        self.assertTrue((self.root / 'var/lib/pacman/local/kernel-demo-2.0.0-1/desc').is_file())
        events = (self.root / 'events').read_text()
        self.assertIn('post_upgrade:2.0.0', events)
        self.assertIn('hook:kernel-v2', events)
        self.assertIn('before:kernel-v1', events)
        self.assertLess(events.index('before:kernel-v1'), events.index('hook:kernel-v2'))

        # Already up to date
        up_to_date = self.run_axon('upg', '--noconfirm', 'kernel-demo')
        self.assertIn('All packages are up to date.', up_to_date.stdout)

        # Tampered v3 upgrade must fail before touching disk or DB
        write_pkg('3.0.0', b'kernel-v3', sha_override='f' * 64)
        bad_upg = self.run_axon('upg', '--noconfirm', 'kernel-demo', success=False)
        self.assertIn('SHA-256 checksum mismatch', bad_upg.stderr)
        self.assertEqual((self.root / 'usr/lib/avoryos/kernel').read_bytes(), b'kernel-v2')
        self.assertTrue((self.root / 'var/lib/pacman/local/kernel-demo-2.0.0-1/desc').is_file())
        self.assertFalse((self.root / 'var/lib/pacman/local/kernel-demo-3.0.0-1').exists())


if __name__ == '__main__':
    unittest.main()
