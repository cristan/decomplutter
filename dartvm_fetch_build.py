from __future__ import annotations

import mmap
import os
import shutil
import stat
import subprocess
import sys
import tempfile

# assume git and cmake (64 bits) command is in PATH
GIT_CMD = "git"
CMAKE_CMD = "cmake"
NINJA_CMD = "ninja"

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
CMAKE_TEMPLATE_FILE = os.path.join(SCRIPT_DIR, 'scripts', 'CMakeLists.txt')
CREATE_SRCLIST_FILE = os.path.join(SCRIPT_DIR, 'scripts', 'dartvm_create_srclist.py')
MAKE_VERSION_FILE = os.path.join(SCRIPT_DIR, 'scripts', 'dartvm_make_version.py')

SDK_DIR = os.path.join(SCRIPT_DIR, 'dartsdk')
BUILD_DIR = os.path.join(SCRIPT_DIR, 'build')

#DART_GIT_URL = 'https://dart.googlesource.com/sdk.git'
DART_GIT_URL = 'https://github.com/dart-lang/sdk.git'
FLUTTER_GIT_URL = 'https://github.com/flutter/flutter.git'

imp_replace_snippet = """import importlib.util
import importlib.machinery

def load_source(modname, filename):
    loader = importlib.machinery.SourceFileLoader(modname, filename)
    spec = importlib.util.spec_from_file_location(modname, filename, loader=loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module
"""

class DartLibInfo:
    def __init__(self, version: str, os_name: str, arch: str, has_compressed_ptrs = None, snapshot_hash = None):
        self.version = version
        self.os_name = os_name
        self.arch = arch
        self.snapshot_hash = snapshot_hash
        if has_compressed_ptrs is None:
            # use same as flutter default configuration
            self.has_compressed_ptrs = os_name != 'ios'
        else:
            self.has_compressed_ptrs = has_compressed_ptrs
        self.lib_name = f'dartvm{version}_{os_name}_{arch}'


def checkout_dart(info: DartLibInfo):
    clonedir = os.path.join(SDK_DIR, 'v'+info.version)

    # if no version file,assume previous clone is failed. delete the whole directory and try again.
    version_file = os.path.join(clonedir, 'runtime', 'vm', 'version.cc')
    if os.path.exists(clonedir) and not os.path.exists(version_file):
        print('Delete incomplete clone directory ' + clonedir)
        def remove_readonly(func, path, _):
            os.chmod(path, stat.S_IWRITE)
            func(path)
        shutil.rmtree(clonedir, onerror=remove_readonly)
    
    # clone Dart source code
    if not os.path.exists(clonedir):
        # minimum clone repository at the target branch
        subprocess.run([GIT_CMD, '-c', 'advice.detachedHead=false', 'clone', '-b', info.version, '--depth', '1', '--filter=blob:none', '--sparse', '--progress', DART_GIT_URL, clonedir], check=True)
        # checkout only needed sources (runtime and tools, and sdk/lib for the names of Dart's libraries)
        # since Dart 3.3 "third_party/double-conversion" is moved to outside of "runtime" directory
        subprocess.run([GIT_CMD, 'sparse-checkout', 'set', 'runtime', 'tools', 'third_party/double-conversion', 'sdk/lib'], cwd=clonedir, check=True)
        # delete some unnecessary files
        with os.scandir(clonedir) as it:
            for entry in it:
                if entry.is_file():
                    os.remove(entry.path)
                elif entry.is_dir() and entry.name == '.git':
                    # should ".git" directory be removed?
                    pass

        if info.snapshot_hash is None:
            # if running with Python 3.12, tools/utils.py should be patched to replace imp module with importlib
            # due to its remotion as stated in: https://docs.python.org/3.12/whatsnew/3.12.html#imp
            if sys.version_info[:2] >= (3, 12):
                utils_path = os.path.join(clonedir, "tools/utils.py")
                if os.path.exists(utils_path):
                    with open(utils_path, "r+") as f:
                        content = f.read()
                        # the python 3.12 warnings are fixed in https://github.com/dart-lang/sdk/commit/a100968232c7492ab0de26897ff019e5784d4d38
                        if r"match_against('^MAJOR (\d+)$', content)" in content:
                            # old Dart version
                            # replace invalid escape sequences strings with raw strings to avoid SyntaxWarning
                            # in future Python versions this warning will raise an error instead of warning
                            # as stated in: https://docs.python.org/3/whatsnew/3.12.html#other-language-changes
                            content = content.replace(" ' awk ", " r' awk ").replace("match_against('", "match_against(r'").replace("re.search('", "re.search(r'")
                            if "import imp\n" in content:
                                content = content.replace("import imp\n", imp_replace_snippet).replace("imp.load_source", "load_source")
                            f.seek(0)
                            f.truncate()
                            f.write(content)
            # make version
            subprocess.run([sys.executable, 'tools/make_version.py', '--output', 'runtime/vm/version.cc', '--input', 'runtime/vm/version_in.cc'], cwd=clonedir, check=True)
        else:
            subprocess.run([sys.executable, MAKE_VERSION_FILE, clonedir, info.snapshot_hash], check=True)
        
        if sys.platform == 'win32':
            # since Dart 3.8, RUNTIME_FUNCTION is declared when DART_HOST_OS_WINDOWS and TARGET_ARCH_ARM64 are set
            # patch "runtime/platform/unwinding_records.h" to remove the declaration
            vers = info.version.split('.', 2)
            if int(vers[0]) >= 3 and int(vers[1]) >= 8:
                with open(os.path.join(clonedir, 'runtime', 'platform', 'unwinding_records.h'), 'r+b') as f:
                    mm = mmap.mmap(f.fileno(), 0)
                    pos = mm.find(b'\n#if !defined(DART_HOST_OS_WINDOWS) || !defined(HOST_ARCH_ARM64)')
                    if pos != -1:
                        # replace "||" with "//" to comment out "!defined(HOST_ARCH_ARM64)"
                        mm[pos+36:pos+38] = b'//'
                    else:
                        # newer Dart version use static_assert for checking RUNTIME_FUNCTION size, comment out that line
                        pos = mm.find(b'\nstatic_assert(sizeof(')
                        if pos != -1:
                            mm[pos+1:pos+3] = b'//'
    
    return clonedir

def cmake_dart(info: DartLibInfo, target_dir: str):
    # Dart 3.11.0+ requires C++20 https://github.com/dart-lang/sdk/commit/3ebbaf08fb9236023b8f37bb9e9de85a9be8e281
    # getting default cpp standard version for Dart SDK from "runtime/tools/run_clang_tidy.dart"
    #   because "build/config/compiler/BUILD.gn" is not fetched
    # example commit for changing cpp version https://github.com/dart-lang/sdk/commit/0a238b382891f8f3164d5ee561468e160f3c554f
    # Note: cpp20 will be used since Dart 3.7
    run_clang_tidy_file = os.path.join(target_dir, 'runtime', 'tools', 'run_clang_tidy.dart')
    with open(run_clang_tidy_file, 'r') as f:
        content = f.read()
        pos = content.find("-std=c++")
        cpp_std = content[pos+8:pos+10]
    
    # On Windows, this needs the settings of windows_build.load_compiler_settings
    # create dartsdk/vx.y.z/CMakefile.list
    with open(CMAKE_TEMPLATE_FILE, 'r') as f:
        code = f.read()
    with open(os.path.join(target_dir, 'CMakeLists.txt'), 'w') as f:
        f.write(code.replace('VERSION_PLACE_HOLDER', info.version).replace('CXX_STD_PLACE_HOLDER', cpp_std))

    # create dartsdk/vx.y.z/Config.cmake.in
    with open(os.path.join(target_dir, 'Config.cmake.in'), 'w') as f:
        f.write('@PACKAGE_INIT@\n\n')
        f.write('include ( "${CMAKE_CURRENT_LIST_DIR}/dartvmTarget.cmake" )\n\n')
    
    # generate source list
    subprocess.run([sys.executable, CREATE_SRCLIST_FILE, target_dir], check=True)
    # cmake -GNinja -Bout3.0.3 -DCMAKE_BUILD_TYPE=Release
    #   add -DTARGET_ARCH=x64 for analyzing x64 libapp.so
    #   add -DTARGET_OS=ios for analyzing ios App
    # Note: pointer compression feature is set from Flutter and no one change it when building app.
    #       so only one build of Dart runtime is enough
    builddir = os.path.join(BUILD_DIR, info.lib_name)
    icu_extra = []
    icu_root = os.environ.get('ICU_ROOT')
    if icu_root:
        icu_extra = [
            f'-DICU_ROOT={icu_root}',
            f'-DICU_INCLUDE_DIR={icu_root}/include',
            f'-DICU_UC_LIBRARY={icu_root}/lib/libicuuc.dylib',
            f'-DICU_DATA_LIBRARY={icu_root}/lib/libicudata.dylib',
        ]
    subprocess.run([CMAKE_CMD, '-GNinja', '-B', builddir, f'-DTARGET_OS={info.os_name}', f'-DTARGET_ARCH={info.arch}',
        f'-DCOMPRESSED_PTRS={1 if info.has_compressed_ptrs else 0}', '-DCMAKE_BUILD_TYPE=Release', '--log-level=NOTICE', *icu_extra],
        cwd=target_dir, check=True)
    
    # build and install dart vm library to packages directory
    subprocess.run([NINJA_CMD], cwd=builddir, check=True)
    subprocess.run([CMAKE_CMD, '--install', '.'], cwd=builddir, check=True)

def source_snapshot_hash(clonedir):
    import hashlib, re
    try:
        make_version = open(os.path.join(clonedir, 'tools', 'make_version.py'), encoding='utf-8', errors='replace').read()
    except OSError:
        return None
    files_block = re.search(r'VM_SNAPSHOT_FILES\s*=\s*\[(.*?)\]', make_version, re.DOTALL)
    if files_block is None:
        return None
    sources = re.findall(r"""['"]([^'"]+\.(?:cc|h))['"]""", files_block.group(1))
    if not sources:
        return None
    md5 = hashlib.md5()
    for name in sources:
        try:
            md5.update(open(os.path.join(clonedir, 'runtime', 'vm', os.path.basename(name)), 'rb').read())
        except OSError:
            return None
    return md5.hexdigest()

def warn_on_snapshot_mismatch(info: DartLibInfo, clonedir: str):
    app_hash = getattr(info, 'snapshot_hash', None)
    if not app_hash:
        return
    src_hash = source_snapshot_hash(clonedir)
    if src_hash is None or src_hash == app_hash:
        return
    bar = '=' * 72
    print(bar)
    print(f'WARNING: snapshot hash mismatch: app {app_hash} vs Dart {info.version} source {src_hash}.')
    print(f'The app was built with a Dart commit whose snapshot format differs from the {info.version}')
    print(f'release tag. Deserializing against this source will most likely crash. Check out the exact')
    print(f'Dart commit the app was built with into {clonedir} and rebuild.')
    print(bar)

def checkout_sdk_lib(info: DartLibInfo) -> str:
    """Returns the directory of the Dart SDK's libraries, adding it to a clone that lacks it."""
    clonedir = checkout_dart(info)
    sdk_lib_dir = os.path.join(clonedir, 'sdk', 'lib')
    if not os.path.exists(sdk_lib_dir):
        subprocess.run([GIT_CMD, 'sparse-checkout', 'add', 'sdk/lib'], cwd=clonedir, check=True)
    return sdk_lib_dir

def flutter_checkout_dir(commit: str) -> str:
    return os.path.join(SDK_DIR, 'flutter-' + commit)

def checkout_flutter(commit: str) -> str | None:
    """Returns the directory with Flutter's source at the commit, or nothing when it can't be downloaded."""
    checkout_dir = flutter_checkout_dir(commit)
    if os.path.exists(checkout_dir):
        return checkout_dir
    os.makedirs(SDK_DIR, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=SDK_DIR) as temporary_dir:
        directory = os.path.join(temporary_dir, 'flutter')
        for command in (['init', directory],
                        ['-C', directory, 'remote', 'add', 'origin', FLUTTER_GIT_URL],
                        ['-C', directory, 'sparse-checkout', 'set', '--no-cone', '/packages/flutter/lib/', '/engine/src/flutter/lib/ui/*.dart'],
                        ['-C', directory, 'fetch', '--depth', '1', '--filter=blob:none', 'origin', commit],
                        ['-C', directory, 'checkout', 'FETCH_HEAD']):
            if subprocess.run([GIT_CMD, *command], capture_output=True).returncode != 0:
                return None
        # shutil.rmtree can't delete Git's read-only files on Windows, but TemporaryDirectory can.
        os.rename(os.path.join(directory, '.git'), os.path.join(temporary_dir, '.git'))
        try:
            os.rename(directory, checkout_dir)
        except OSError:
            # Fails when another decompilation has downloaded it in the meantime.
            if not os.path.exists(checkout_dir):
                raise
    return checkout_dir

def fetch_and_build(info: DartLibInfo):
    outdir = checkout_dart(info)
    warn_on_snapshot_mismatch(info, outdir)
    cmake_dart(info, outdir)

if __name__ == "__main__":
    ver = sys.argv[1]
    os_name = 'android' if len(sys.argv) < 3 else sys.argv[2]
    arch = 'arm64' if len(sys.argv) < 4 else sys.argv[3]
    snapshot_hash = None if len(sys.argv) < 5 else sys.argv[4]
    info = DartLibInfo(ver, os_name, arch, snapshot_hash=snapshot_hash)
    fetch_and_build(info)
