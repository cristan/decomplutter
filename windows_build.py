import json
import os
import subprocess
import sys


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
