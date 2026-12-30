import io
import json
import os
import shutil
import subprocess
import sys
import zipfile
from urllib.request import urlopen

ICU_LIB_URL = 'https://github.com/unicode-org/icu/releases/download/release-73-2/icu4c-73_2-Win64-MSVC2019.zip'

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
BIN_DIR = os.path.join(SCRIPT_DIR, 'bin')
ICU_WINDOWS_DIR = os.path.join(SCRIPT_DIR, 'external', 'icu-windows')


def load_compiler_settings():
    if os.environ.get('VSCMD_ARG_TGT_ARCH') == 'x64':
        return
    vswhere_file = os.path.join(os.environ['ProgramFiles(x86)'], 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
    if not os.path.isfile(vswhere_file):
        sys.exit("Cannot find Visual Studio's build tools. README.md shows how to install them.")
    visual_studio_dir = subprocess.check_output([vswhere_file, '-latest', '-products', '*', '-requires', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64',
                                                 '-property', 'installationPath'], text=True).strip()
    if not visual_studio_dir:
        sys.exit('Visual Studio is installed without its C++ compiler. README.md shows how to install it.')
    vcvars_file = os.path.join(visual_studio_dir, 'VC', 'Auxiliary', 'Build', 'vcvars64.bat')
    print_environment = 'import json, os; print(json.dumps(dict(os.environ)))'
    environment = subprocess.check_output(f'"{vcvars_file}" > nul && "{sys.executable}" -c "{print_environment}"', shell=True, text=True)
    os.environ.update(json.loads(environment))


def install_icu():
    if not os.path.isdir(ICU_WINDOWS_DIR):
        print('Downloading ICU library from ' + ICU_LIB_URL)
        with urlopen(ICU_LIB_URL) as response:
            release = io.BytesIO(response.read())
        with zipfile.ZipFile(release) as release_zip:
            icu_zip = release_zip.read(release_zip.namelist()[-1])
        with zipfile.ZipFile(io.BytesIO(icu_zip)) as icu_files:
            icu_files.extractall(ICU_WINDOWS_DIR + '-incomplete')
        os.rename(ICU_WINDOWS_DIR + '-incomplete', ICU_WINDOWS_DIR)

    os.makedirs(BIN_DIR, exist_ok=True)
    # The version in these names MUST match ICU_LIB_URL
    for dll_name in ('icudt73.dll', 'icuuc73.dll'):
        if not os.path.isfile(os.path.join(BIN_DIR, dll_name)):
            shutil.copy(os.path.join(ICU_WINDOWS_DIR, 'bin64', dll_name), BIN_DIR)
