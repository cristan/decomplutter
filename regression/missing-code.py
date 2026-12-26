#!/usr/bin/env python3
# usage: missing-code.py <dart dir before> <dart dir after>
# Lists functions that dart/ names by address, calls in assembly or has in dispatch_table.txt without having their code,
# except assembly calls that name an SDK or Flutter function.
import pathlib
import re
import sys

ADDRESS_OF_CODE_PATTERN = re.compile(r'// 0x\w+ bytes at 0x(\w+)$', re.M)
MADE_UP_NAME_PATTERN = re.compile(r'\b((?:fn|closure)_0x([0-9a-f]+))')
CALL_IN_ASSEMBLY_PATTERN = re.compile(r'\bbl? +#0x(\w+) +(?:;|//) (\[(?!dart:(?!mixin_deduplication)|package:flutter(?:_localizations)?/).*?\] [^",\n]+)')
TABLE_ENTRY_PATTERN = re.compile(r'^(-?0x\w+): 0x(\w+)$', re.M)


def missing_code(dart_dir):
    files = {path: path.read_text() for path in sorted(pathlib.Path(dart_dir).rglob('*.dart'))}
    written_addresses = {address for dart in files.values() for address in ADDRESS_OF_CODE_PATTERN.findall(dart)}
    missing = {}
    for path, dart in files.items():
        for name, address in MADE_UP_NAME_PATTERN.findall(dart):
            missing.setdefault(address, (name, path))
        for address, name in CALL_IN_ASSEMBLY_PATTERN.findall(dart):
            missing.setdefault(address, (name.strip(), path))
    table = pathlib.Path(dart_dir) / 'dispatch_table.txt'
    if table.exists():
        for index, address in TABLE_ENTRY_PATTERN.findall(table.read_text()):
            missing.setdefault(address, (f'at {index}', table))
    return {address: name_and_path for address, name_and_path in missing.items() if address not in written_addresses}


before, after = (missing_code(dart_dir) for dart_dir in sys.argv[1:])
print(f'functions whose code dart/ refers to but lacks: {len(before)} -> {len(after)}')
for address in sorted(after.keys() - before.keys(), key=lambda address: int(address, 16)):
    name, path = after[address]
    print(f'  0x{address} {name}, in {path.relative_to(sys.argv[2])}')
