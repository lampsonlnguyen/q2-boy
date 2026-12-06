#!/usr/bin/env python3
"""Annotate the crash lines of a Pocket Boy log (q2-boy.log or q2-boy-previous.log)
with function names and source lines.

    python3 tools/symbolize-crash.py q2-boy-previous.log symbols/

The symbols folder is the release's q2-boy-symbols.tar.gz, extracted: the
unstripped q2-boy and core .so files of the same version as the log.
Uses llvm-symbolizer (or addr2line) from PATH.
"""
import re
import shutil
import subprocess
import sys
from pathlib import Path

LINE = re.compile(r'(0x[0-9a-f]+)\s+([^\s+]+)\+(0x[0-9a-f]+)')


def elf_type(path):
    with open(path, 'rb') as f:
        head = f.read(18)
    return int.from_bytes(head[16:18], 'little') if head[:4] == b'\x7fELF' else None


def symbolize(binary, address):
    tool = shutil.which('llvm-symbolizer')
    if tool:
        out = subprocess.run([tool, '--obj', str(binary), '--functions=linkage', '--inlining=false', address],
                             capture_output=True, text=True).stdout.split('\n')
        name, where = (out + ['', ''])[:2]
    else:
        tool = shutil.which('addr2line') or shutil.which('llvm-addr2line')
        if not tool:
            sys.exit('llvm-symbolizer or addr2line is required')
        out = subprocess.run([tool, '-f', '-e', str(binary), address], capture_output=True, text=True).stdout.split('\n')
        name, where = (out + ['', ''])[:2]
    if not name or name == '??':
        return None
    return name if where.startswith('??') else f'{name} ({where})'


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    report, symbols = Path(sys.argv[1]), Path(sys.argv[2])
    cache = {}
    for line in report.read_text(errors='replace').splitlines():
        match = LINE.search(line)
        if match and (symbols / match[2]).is_file():
            absolute, module, offset = match.groups()
            binary = symbols / module
            # The player is a fixed-address executable; cores are position independent.
            address = absolute if elf_type(binary) == 2 else offset
            key = (module, address)
            if key not in cache:
                cache[key] = symbolize(binary, address)
            if cache[key]:
                line += '  ' + cache[key]
        print(line)


if __name__ == '__main__':
    main()
