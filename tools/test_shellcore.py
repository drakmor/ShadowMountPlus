#!/usr/bin/env python3
"""Run host ShellCore ownership regressions without console or PS4 profiles."""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='sm-shellcore-') as directory:
        build = Path(directory)
        source = (root / 'src/sm_shellcore_remote.c').read_text(encoding='utf-8')
        function = re.search(r'^static int privileged_ptrace\([^;{]*\) \{.*?^\}',
                             source, re.MULTILINE | re.DOTALL)
        if not function:
            raise RuntimeError('Cannot find privileged_ptrace')
        (build / 'remote_ptrace.inc').write_text(function.group(0), encoding='utf-8')
        attach_names = ('wait_for_remote_stop', 'sm_remote_process_attach')
        attach_functions = []
        for name in attach_names:
            match = re.search(r'^(?:static )?bool ' + name + r'\([^;{]*\) \{.*?^\}',
                              source, re.MULTILINE | re.DOTALL)
            if not match:
                raise RuntimeError('Cannot find ' + name)
            attach_functions.append(match.group(0))
        attach_defines = re.findall(r'^#define SHELLCORE_ATTACH_.*$', source, re.MULTILINE)
        (build / 'remote_attach.inc').write_text(
            '\n'.join(attach_defines + attach_functions), encoding='utf-8')
        source = (root / 'src/sm_shellcore_hooks.c').read_text(encoding='utf-8')
        # Linux socket constants differ; inspect the bridge without executing it.
        source = re.sub(r'_Static_assert\((?:SOL_SOCKET|SO_SNDTIMEO|SO_RCVTIMEO)\b.*?;',
                        '', source, flags=re.DOTALL)
        (build / 'shellcore_hooks.inc').write_text(source, encoding='utf-8')
        for test in ('remote', 'attach', 'hooks'):
            binary = build / test
            command = shlex.split(os.environ.get('CC', 'cc')) + [
                '-std=gnu11', '-O1', '-g', '-pthread', '-Wall', '-Wextra', '-Werror',
                '-I' + str(root / 'include'), '-I' + str(build),
                str(root / ('tests/test_shellcore_' + test + '.c')), '-o', str(binary)]
            if test == 'remote':
                # Redirect only the detector's stat calls, keeping libc and
                # sanitizer filesystem operations on the real implementation.
                source = (root / 'src/sm_shellcore_offsets.c').read_text(encoding='utf-8')
                source = re.sub(r'\bstat\(', 'sm_test_stat(', source)
                source = ('#include <sys/stat.h>\n'
                          'int sm_test_stat(const char *, struct stat *);\n' + source)
                offsets = build / 'shellcore_offsets.c'
                offsets.write_text(source, encoding='utf-8')
                command += [str(offsets), '-I' + str(root / 'src')]
            if test == 'hooks':
                command += [str(root / 'src/sm_shellcore_bridge.S'), '-Wl,-z,noexecstack']
            if args.sanitize:
                command += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
            subprocess.run(command, check=True)
            subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == '__main__':
    main()
