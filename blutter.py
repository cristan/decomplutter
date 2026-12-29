#!/usr/bin/python3
import argparse
import ctypes
import glob
import mmap
import os
import platform
import shutil
import subprocess
import sys
import zipfile
import tempfile

from dartvm_fetch_build import DartLibInfo
from source_classes import source_classes_file

CMAKE_CMD = "cmake"
NINJA_CMD = "ninja"

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
BIN_DIR = os.path.join(SCRIPT_DIR, 'bin')
PKG_INC_DIR = os.path.join(SCRIPT_DIR, 'packages', 'include')
PKG_LIB_DIR = os.path.join(SCRIPT_DIR, 'packages', 'lib')
BUILD_DIR = os.path.join(SCRIPT_DIR, 'build')


class BlutterInput:
    def __init__(self, libapp_path: str, dart_info: DartLibInfo, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str], best_effort: bool = False, external_api_map: str | None = None):
        self.libapp_path = libapp_path
        # The hashes in libflutter.so, one of which is a commit of Flutter.
        self.flutter_commits = flutter_commits
        self.best_effort = best_effort and not no_analysis
        self.external_api_map = external_api_map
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


def find_lib_files(indir: str):
    app_file = os.path.join(indir, 'libapp.so')
    if not os.path.isfile(app_file):
        app_file = os.path.join(indir, 'App')
        if not os.path.isfile(app_file):
            sys.exit("Cannot find libapp file")
    
    flutter_file = os.path.join(indir, 'libflutter.so')
    if not os.path.isfile(flutter_file):
        flutter_file = os.path.join(indir, 'Flutter')
        if not os.path.isfile(flutter_file):
            sys.exit("Cannot find libflutter file")
    
    return os.path.abspath(app_file), os.path.abspath(flutter_file)

def extract_libs_from_apk(apk_file: str, out_dir: str):
    with zipfile.ZipFile(apk_file, "r") as zf:
        try:
            app_info = zf.getinfo('lib/arm64-v8a/libapp.so')
            flutter_info = zf.getinfo('lib/arm64-v8a/libflutter.so')
        except:
            sys.exit("Cannot find libapp.so or libflutter.so in the APK")

        zf.extract(app_info, out_dir)
        zf.extract(flutter_info, out_dir)

        app_file = os.path.join(out_dir, app_info.filename)
        flutter_file = os.path.join(out_dir, flutter_info.filename)
        return app_file, flutter_file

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

# Includes compressed and swapped memory, which `ps` leaves out.
def memory_footprint(pid: int) -> int:
    rusage_info_v0 = (ctypes.c_uint64 * 12)()
    ctypes.CDLL(None).proc_pid_rusage(pid, 0, rusage_info_v0)
    ri_phys_footprint = rusage_info_v0[9]
    return ri_phys_footprint

# macOS crashes when a process uses far too much memory, and doesn't enforce the memory limits of setrlimit.
def run_within_half_of_memory(command: list[str]):
    limit = os.sysconf('SC_PAGE_SIZE') * os.sysconf('SC_PHYS_PAGES') // 2
    with subprocess.Popen(command) as running:
        while running.poll() is None:
            children = subprocess.run(['pgrep', '-P', str(running.pid)], capture_output=True, text=True).stdout.split()
            pids = [running.pid, *map(int, children)]
            if sum(map(memory_footprint, pids)) > limit:
                subprocess.run(['kill', '-9', *map(str, pids)])
                sys.exit(f"Stopped decomplutter, because it used more than {limit / 2**30:.0f} GB, half of this computer's memory")
            try:
                running.wait(timeout=0.5)
            except subprocess.TimeoutExpired:
                pass
    if running.returncode != 0:
        raise subprocess.CalledProcessError(running.returncode, command)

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

        vscmd_ver = os.getenv('VSCMD_VER')
        assert vscmd_ver is not None, "Need run blutter in Visual Studio Develeper console"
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

        classes_file = source_classes_file(input.flutter_commits if names_flutter_libraries(input.libapp_path) else None, input.dart_info, PKG_LIB_DIR)

        # execute blutter    
        command = [input.blutter_file, '-i', input.libapp_path, '-o', input.outdir] + (['--source-classes', classes_file] if classes_file else [])
        if platform.system() == 'Darwin':
            run_within_half_of_memory(command)
        else:
            subprocess.run(command, check=True)

def main_no_flutter(libapp_path: str, dart_version: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str] | None = None, best_effort: bool = False, external_api_map: str | None = None):
    version, os_name, arch = dart_version.split('_')
    dart_info = DartLibInfo(version, os_name, arch)
    input = BlutterInput(libapp_path, dart_info, outdir, rebuild_blutter, create_vs_sln, no_analysis, flutter_commits or [], best_effort, external_api_map)
    build_and_run(input)
    
def main2(libapp_path: str, libflutter_path: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str] | None = None, best_effort: bool = False, external_api_map: str | None = None):
    dart_info = get_dart_lib_info(libapp_path, libflutter_path)
    from extract_dart_info import extract_libflutter_info
    input = BlutterInput(libapp_path, dart_info, outdir, rebuild_blutter, create_vs_sln, no_analysis,
                         flutter_commits or extract_libflutter_info(libflutter_path)[0], best_effort, external_api_map)
    build_and_run(input)

def main(indir: str, outdir: str, rebuild_blutter: bool, create_vs_sln: bool, no_analysis: bool, flutter_commits: list[str] | None = None, best_effort: bool = False, external_api_map: str | None = None):
    if indir.endswith(".apk"):
        with tempfile.TemporaryDirectory() as tmp_dir:
            libapp_file, libflutter_file = extract_libs_from_apk(indir, os.path.abspath(outdir) if create_vs_sln else tmp_dir)
            main2(
                libapp_file,
                libflutter_file,
                outdir,
                rebuild_blutter,
                create_vs_sln,
                no_analysis,
                flutter_commits,
                best_effort,
                external_api_map,
            )
    else:
        libapp_file, libflutter_file = find_lib_files(indir)
        main2(libapp_file, libflutter_file, outdir, rebuild_blutter, create_vs_sln, no_analysis, flutter_commits, best_effort, external_api_map)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        prog='B(l)utter',
        description='Reversing a flutter application tool')
    # TODO: accept ipa
    parser.add_argument('indir', help='An apk or a directory that contains both libapp.so and libflutter.so')
    parser.add_argument('outdir', help='An output directory')
    parser.add_argument('--rebuild', action='store_true', default=False, help='Force rebuild the Blutter executable')
    parser.add_argument('--vs-sln', action='store_true', default=False, help='Generate Visual Studio solution at <outdir>')
    parser.add_argument('--no-analysis', action='store_true', default=False, help='Do not build with code analysis')
    parser.add_argument('--best-effort', action='store_true', default=False, help='Keep partially recovered bodies after strict gates, for static migration only')
    parser.add_argument('--external-api-map', help='Normalized version-bound public dependency API mapping')
    # rare usage scenario
    parser.add_argument('--dart-version', help='Run without libflutter (indir become libapp.so) by specify dart version such as "3.4.2_android_arm64"')
    parser.add_argument('--flutter-commit', action='append', help="Override the Flutter framework commit or local checkout used for source names and types; may be repeated for candidates")
    args = parser.parse_args()

    if args.dart_version is None:
        main(args.indir, args.outdir, args.rebuild, args.vs_sln, args.no_analysis, args.flutter_commit, args.best_effort, args.external_api_map)
    else:
        main_no_flutter(args.indir, args.dart_version, args.outdir, args.rebuild, args.vs_sln, args.no_analysis,
                        args.flutter_commit or [], args.best_effort, args.external_api_map)
