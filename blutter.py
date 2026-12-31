#!/usr/bin/python3
from __future__ import annotations

import argparse
import glob
import mmap
import os
import platform
import shutil
import subprocess
import sys
import zipfile
import tempfile
from contextlib import ExitStack

from dartvm_fetch_build import DartLibInfo, checkout_flutter, checkout_sdk_lib, flutter_checkout_dir

CMAKE_CMD = "cmake"
NINJA_CMD = "ninja"

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
BIN_DIR = os.path.join(SCRIPT_DIR, 'bin')
PKG_INC_DIR = os.path.join(SCRIPT_DIR, 'packages', 'include')
PKG_LIB_DIR = os.path.join(SCRIPT_DIR, 'packages', 'lib')
BUILD_DIR = os.path.join(SCRIPT_DIR, 'build')


class BlutterInput:
    def __init__(self, libapp_path: str, dart_info: DartLibInfo, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str]):
        self.libapp_path = libapp_path
        # The hashes in libflutter.so, one of which is a commit of Flutter.
        self.flutter_commits = flutter_commits
        self.dart_info = dart_info
        self.outdir = outdir
        self.rebuild_blutter = rebuild_blutter
        self.create_vs_sln = create_vs_sln

        self.no_analysis = no_analysis

        self.name_suffix = ''
        if not dart_info.has_compressed_ptrs:
            self.name_suffix += '_no-compressed-ptrs'
        if no_analysis:
            self.name_suffix += '_no-analysis'
        # derive blutter executable filename
        self.blutter_name = f'blutter_{dart_info.lib_name}{self.name_suffix}'
        self.blutter_file = os.path.join(BIN_DIR, self.blutter_name) + ('.exe' if os.name == 'nt' else '')


def find_lib_files(indir: str) -> tuple[str, str] | None:
    app_file = os.path.join(indir, 'libapp.so')
    if not os.path.isfile(app_file):
        app_file = os.path.join(indir, 'App')
        if not os.path.isfile(app_file):
            return None
    
    flutter_file = os.path.join(indir, 'libflutter.so')
    if not os.path.isfile(flutter_file):
        flutter_file = os.path.join(indir, 'Flutter')
        if not os.path.isfile(flutter_file):
            return None
    
    return os.path.abspath(app_file), os.path.abspath(flutter_file)

def extract_libs_from_apks(apk_files: list[str], out_dir: str):
    names = ('lib/arm64-v8a/libapp.so', 'lib/arm64-v8a/libflutter.so')
    with ExitStack() as stack:
        libraries = {}
        owners = {}
        for path in apk_files:
            try:
                archive = stack.enter_context(zipfile.ZipFile(path))
            except (OSError, zipfile.BadZipFile) as error:
                sys.exit(f'Cannot open {path}: {error}')
            for name in names:
                try:
                    entry = archive.getinfo(name)
                except KeyError:
                    continue
                if name in libraries:
                    first = os.path.basename(owners[name])
                    second = os.path.basename(path)
                    library = os.path.basename(name)
                    sys.exit(f'Both {first} and {second} contain {library}. Pass the one you want to decompile.')
                libraries[name] = archive, entry
                owners[name] = path

        for name in names:
            if name not in libraries:
                sys.exit(f'Cannot find {os.path.basename(name)} in the supplied APKs')
        files = []
        for name in names:
            archive, entry = libraries[name]
            files.append(archive.extract(entry, out_dir))
        return tuple(files)


def find_compat_macro(dart_version: str, no_analysis: bool):
    macros = []
    include_path = os.path.join(PKG_INC_DIR, f'dartvm{dart_version}')
    vm_path = os.path.join(include_path, 'vm')
    with open(os.path.join(vm_path, 'object_store.h'), 'rb') as f:
        mm = mmap.mmap(f.fileno(), 0, access = mmap.ACCESS_READ)
        # [vm] Simplify and optimize method extractors
        # https://github.com/dart-lang/sdk/commit/b9b341f4a71b3ac8c9810eb24e318287798457ae#diff-545efb05c0f9e7191a855bca5e463f8f7f68079f74056f0040196c666b3bb8f0
        if mm.find(b'build_generic_method_extractor_code)') == -1:
            macros.append('-DNO_METHOD_EXTRACTOR_STUB=1')

    # [vm/compiler] Pass arguments in registers
    # https://github.com/dart-lang/sdk/commit/2dae577c676a16afe99f9a7058de51ef381b983f
    with open(os.path.join(vm_path, 'constants_arm64.h'), 'rb') as f:
        mm = mmap.mmap(f.fileno(), 0, access = mmap.ACCESS_READ)
        if mm.find(b'struct DartCallingConvention') == -1:
            macros.append('-DNO_REGISTER_ARGUMENTS=1')

    with open(os.path.join(vm_path, 'object.h'), 'rb') as f:
        mm = mmap.mmap(f.fileno(), 0, access = mmap.ACCESS_READ)
        # [vm] Refactor access to Integer value
        # https://github.com/dart-lang/sdk/commit/84fd647969f0d74ab63f0994d95b5fc26cac006a
        if mm.find(b'AsTruncatedInt64Value()') == -1:
            macros.append('-DUNIFORM_INTEGER_ACCESS=1')
        # [vm] Remove the VM isolate
        # https://github.com/dart-lang/sdk/commit/d36adbacafee01d9852cf8e960cf2d8654d91e7e
        # A function whose Code object was discarded points at the UnknownDartCode stub, which since
        # Dart 3.13 reports the stub's own payload start and size instead of 0 and kUwordMax.
        if mm.find(b'IsUnknownDartCode') != -1 and mm.find(b'if (IsUnknownDartCode(code)) return kUwordMax;') == -1:
            macros.append('-DUNKNOWN_DART_CODE_HAS_PAYLOAD=1')
    
    with open(os.path.join(vm_path, 'thread.h'), 'rb') as f:
        mm = mmap.mmap(f.fileno(), 0, access = mmap.ACCESS_READ)
        if mm.find(b'shared_field_table_values_offset()') == -1:
            macros.append('-DNO_SHARED_FIELD_TABLE=1')

    if no_analysis:
        macros.append('-DNO_CODE_ANALYSIS=1')

    # Dart >= 3.13 single-snapshot layout (_kDartSnapshotData/_kDartSnapshotText).
    # Also auto-detected in pch.h via kSnapshotDataAsmSymbol; keep both so the
    # flag is set even if header detection is missed during a partial rebuild.
    try:
        major_s, minor_s, *_ = dart_version.split('.')
        if (int(major_s), int(minor_s)) >= (3, 13):
            macros.append('-DBLUTTER_DART_SINGLE_SNAPSHOT=1')
    except Exception:
        pass
    
    return macros

def cmake_blutter(input: BlutterInput):
    blutter_dir = os.path.join(SCRIPT_DIR, 'blutter')
    builddir = os.path.join(BUILD_DIR, input.blutter_name)
    
    macros = find_compat_macro(input.dart_info.version, input.no_analysis)
    my_env = None
    if platform.system() == 'Darwin':
        mac_ver = int(platform.mac_ver()[0].split('.', 1)[0])
        if mac_ver < 14:
            llvm_path = subprocess.run(['brew', '--prefix', 'llvm@16'], capture_output=True, check=True).stdout.decode().strip()
            clang_file = os.path.join(llvm_path, 'bin', 'clang')
            my_env = {**os.environ, 'CC': clang_file, 'CXX': clang_file+'++'}
    # cmake -GNinja -Bbuild -DCMAKE_BUILD_TYPE=Release
    subprocess.run([CMAKE_CMD, '-GNinja', '-B', builddir, f'-DDARTLIB={input.dart_info.lib_name}', f'-DNAME_SUFFIX={input.name_suffix}', '-DCMAKE_BUILD_TYPE=Release', '--log-level=NOTICE'] + macros, cwd=blutter_dir, check=True, env=my_env)

    # build and install blutter
    subprocess.run([NINJA_CMD], cwd=builddir, check=True)
    subprocess.run([CMAKE_CMD, '--install', '.'], cwd=builddir, check=True)

def get_dart_lib_info(libapp_path: str, libflutter_path: str) -> DartLibInfo:
    # getting dart version
    from extract_dart_info import extract_dart_info
    dart_version, snapshot_hash, flags, arch, os_name = extract_dart_info(libapp_path, libflutter_path)
    print(f'Dart version: {dart_version}, Snapshot: {snapshot_hash}, Target: {os_name} {arch}')
    print('flags: ' + ' '.join(flags))

    has_compressed_ptrs = 'compressed-pointers' in flags
    return DartLibInfo(dart_version, os_name, arch, has_compressed_ptrs, snapshot_hash)

def names_flutter_libraries(libapp_path: str) -> bool:
    """Returns whether the app has the names of Flutter's libraries, which an obfuscated app has lost."""
    with open(libapp_path, 'rb') as f:
        return b'package:flutter/src/widgets/framework.dart' in f.read()

def source_options(dart_info: DartLibInfo, flutter_commits: list[str] | None) -> list[str]:
    """Returns the options that tell blutter where the source of the Dart SDK and Flutter is, after downloading it."""
    try:
        options = ['--dart-sdk-lib', checkout_sdk_lib(dart_info)]
    except subprocess.CalledProcessError:
        print("Without the Dart SDK's source, dart/ has names such as field_c")
        return []
    if flutter_commits is None:
        return options
    for commit in sorted(flutter_commits, key=lambda commit: not os.path.exists(flutter_checkout_dir(commit))):
        if flutter_dir := checkout_flutter(commit):
            return [*options, '--flutter', flutter_dir]
    print("Without Flutter's source, dart/ has names such as field_c")
    return options

def newest_mtime(directory: str):
    return max(os.path.getmtime(os.path.join(root, filename))
               for root, _, filenames in os.walk(directory)
               for filename in filenames)

def build_and_run(input: BlutterInput):
    major, minor = input.dart_info.version.split('.')[:2]
    if (int(major), int(minor)) < (3, 1):
        sys.exit(f'This app was built with Dart {input.dart_info.version}, but only Dart 3.1 and later are supported.\n'
                 "Please open an issue with the app's name if you want support for it.")

    blutter_dir = os.path.join(SCRIPT_DIR, 'blutter')
    if os.path.isfile(input.blutter_file) and not input.rebuild_blutter \
            and newest_mtime(blutter_dir) > os.path.getmtime(input.blutter_file):
        print(f'Blutter source is newer than {input.blutter_file}, rebuilding')
        input.rebuild_blutter = True

    if os.name == 'nt' and (not os.path.isfile(input.blutter_file) or input.rebuild_blutter or input.create_vs_sln):
        from windows_build import install_icu, load_compiler_settings
        load_compiler_settings()
        install_icu()

    if not os.path.isfile(input.blutter_file) or input.rebuild_blutter:
        # before fetch and build, check the existence of compiled library first
        #   so the src and build directories can be deleted
        if os.name == 'nt':
            dartlib_file = os.path.join(PKG_LIB_DIR, input.dart_info.lib_name+'.lib')
        else:
            dartlib_file = os.path.join(PKG_LIB_DIR, 'lib'+input.dart_info.lib_name+'.a')
        if not os.path.isfile(dartlib_file):
            from dartvm_fetch_build import fetch_and_build
            fetch_and_build(input.dart_info)
        
        input.rebuild_blutter = True

    # creating Visual Studio solution overrides building
    if input.create_vs_sln:
        macros = find_compat_macro(input.dart_info.version, input.no_analysis)
        blutter_dir = os.path.join(SCRIPT_DIR, 'blutter')
        dbg_output_path = os.path.abspath(os.path.join(input.outdir, 'out'))
        dbg_cmd_args = f'-i {input.libapp_path} -o {dbg_output_path}'

        vscmd_ver = os.environ['VSCMD_VER']
        if vscmd_ver.startswith('18.'):
            generator = 'Visual Studio 18 2026'
        elif vscmd_ver.startswith('17.'):
            generator = 'Visual Studio 17 2022'
        else:
            assert False, "Unknown Visual Studio version"

        subprocess.run([CMAKE_CMD, '-G', generator, '-A', 'x64', '-B', input.outdir, f'-DDARTLIB={input.dart_info.lib_name}', 
                        f'-DNAME_SUFFIX={input.name_suffix}', f'-DDBG_CMD:STRING={dbg_cmd_args}'] + macros + [blutter_dir], check=True)
        dbg_exe_dir = os.path.join(input.outdir, 'Debug')
        os.makedirs(dbg_exe_dir, exist_ok=True)
        for filename in glob.glob(os.path.join(BIN_DIR, '*.dll')):
            shutil.copy(filename, dbg_exe_dir)
    else:
        if input.rebuild_blutter:
            # do not use SDK path for checking source code because Blutter does not depended on it and SDK might be removed
            cmake_blutter(input)
            assert os.path.isfile(input.blutter_file), "Build complete but cannot find Blutter binary: " + input.blutter_file

        # execute blutter    
        subprocess.run([input.blutter_file, '-i', input.libapp_path, '-o', input.outdir]
                       + source_options(input.dart_info, input.flutter_commits if names_flutter_libraries(input.libapp_path) else None), check=True)

def main_no_flutter(libapp_path: str, dart_version: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str]):
    version, os_name, arch = dart_version.split('_')
    dart_info = DartLibInfo(version, os_name, arch)
    input = BlutterInput(libapp_path, dart_info, outdir, rebuild_blutter, create_vs_sln, no_analysis, flutter_commits)
    build_and_run(input)
    
def main2(libapp_path: str, libflutter_path: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, check_snapshot=False):
    dart_info = get_dart_lib_info(libapp_path, libflutter_path)
    if check_snapshot:
        # The Dart VM embeds the snapshot version as a null-terminated string.
        with open(libflutter_path, 'rb') as engine, mmap.mmap(engine.fileno(), 0, access=mmap.ACCESS_READ) as data:
            if data.find(b'\0' + dart_info.snapshot_hash.encode() + b'\0') < 0:
                sys.exit('The APKs do not have matching Dart snapshot versions')
    from extract_dart_info import extract_libflutter_info
    input = BlutterInput(libapp_path, dart_info, outdir, rebuild_blutter, create_vs_sln, no_analysis, extract_libflutter_info(libflutter_path)[0])
    build_and_run(input)

def main(indir: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool):
    if os.path.isfile(indir) and indir.endswith(".apk"):
        with tempfile.TemporaryDirectory() as tmp_dir:
            libapp_file, libflutter_file = extract_libs_from_apks([indir], os.path.abspath(outdir) if create_vs_sln else tmp_dir)
            main2(libapp_file, libflutter_file, outdir, rebuild_blutter, create_vs_sln, no_analysis)
    else:
        libraries = find_lib_files(indir) if os.path.isdir(indir) else None
        if libraries is not None:
            libapp_file, libflutter_file = libraries
            main2(libapp_file, libflutter_file, outdir, rebuild_blutter, create_vs_sln, no_analysis)
            return
        if os.path.isdir(indir):
            with os.scandir(indir) as entries:
                apk_files = sorted(entry.path for entry in entries if entry.is_file() and entry.name.endswith('.apk'))
        else:
            apk_files = []
        if not apk_files:
            sys.exit('Cannot find libapp file and libflutter file, or APK files in the input folder')
        with tempfile.TemporaryDirectory() as tmp_dir:
            libapp_file, libflutter_file = extract_libs_from_apks(apk_files, os.path.abspath(outdir) if create_vs_sln else tmp_dir)
            main2(libapp_file, libflutter_file, outdir, rebuild_blutter, create_vs_sln, no_analysis, check_snapshot=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        prog='B(l)utter',
        description='Reversing a flutter application tool')
    # TODO: accept ipa
    parser.add_argument('indir', help='An APK, a folder of APKs, or a directory that contains libapp.so and libflutter.so')
    parser.add_argument('outdir', help='An output directory')
    parser.add_argument('--rebuild', action='store_true', default=False, help='Force rebuild the Blutter executable')
    parser.add_argument('--vs-sln', action='store_true', default=False, help='Generate Visual Studio solution at <outdir>')
    parser.add_argument('--no-analysis', action='store_true', default=False, help='Do not build with code analysis')
    # rare usage scenario
    parser.add_argument('--dart-version', help='Run without libflutter (indir become libapp.so) by specify dart version such as "3.4.2_android_arm64"')
    parser.add_argument('--flutter-commit', help="With --dart-version: the commit of the app's Flutter, whose source gives names and types")
    args = parser.parse_args()

    if args.dart_version is None:
        main(args.indir, args.outdir, args.rebuild, args.vs_sln, args.no_analysis)
    else:
        main_no_flutter(args.indir, args.dart_version, args.outdir, args.rebuild, args.vs_sln, args.no_analysis, [args.flutter_commit] if args.flutter_commit else [])
