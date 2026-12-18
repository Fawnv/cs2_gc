"""Build the optional Windows editor bundle with python tools/build_gui_tools.py."""
from pathlib import Path
import subprocess
import sys


def main():
    tools = Path(__file__).resolve().parent
    repo = tools.parent
    build = repo / 'build' / 'gui_tools'
    build.mkdir(parents=True, exist_ok=True)
    assets = ['skin_editor.html', 'skin_editor_text.js', 'weapon_editor.html',
              'weapon_editor_text.js', 'music_cutter.html', 'convert_audio.ps1']
    command = [sys.executable, '-m', 'PyInstaller', '--noconfirm', '--onedir', '--noupx',
               '--name', 'gc_tools', '--distpath', str(repo / 'release' / 'tools'),
               '--workpath', str(build), '--specpath', str(build)]
    for asset in assets:
        command.extend(['--add-data', str(tools / asset) + ';.'])
    subprocess.run([*command, str(tools / 'gui_tools.py')], check=True)


if __name__ == '__main__':
    main()
