"""Native Linux candidate launcher, frozen with Python for Steam Deck deployment."""
import argparse
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys

APP = Path(sys.executable).resolve().parent if getattr(sys, 'frozen', False) else Path(__file__).resolve().parent
MODULE_NAMES = ('libSceFiber.sprx', 'ulobjmgr.sprx', 'libSceUlt.sprx')
PROFILE = {'name': 'Scarlet', 'title_id': 'CUSA14173', 'version': '01.08', 'slug': 'doax3-scarlet'}
if (APP / 'share/game.json').is_file():
    PROFILE = json.loads((APP / 'share/game.json').read_text())
NAME = 'DOAX3 ' + PROFILE['name']


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def graphics_config(user, sports_30):
    config = user / ('graphics-oled-sports-mailbox.ini' if sports_30 else 'graphics.ini')
    if config.exists():
        return config
    previous = user / 'graphics-oled-sports.ini'
    if sports_30 and previous.is_file():
        # The .2 profile used FIFO. Carry forward other settings and comments.
        content, count = re.subn(rb'(?m)^(vsync=[ \t]*)[+-]?\d+', rb'\g<1>0', previous.read_bytes())
        if not count:
            content += b'\nvsync=0\n'
    else:
        display = 'fullscreen' if sports_30 else 'borderless'
        resolution = '1280x720' if sports_30 else '1920x1080'
        content = ('upscaler=off\nobject_motion=0\njitter=0\nasync_shaders=1\n'
                   f'display_mode={display}\nvsync={0 if sports_30 else 1}\nfps_limit=30\nengine_fps=60\n'
                   f'output_res={resolution}\nframes_queued=1\n').encode()
    # The launch lock serializes initialization. Only publish a complete profile.
    temporary = config.with_suffix('.ini.tmp')
    temporary.write_bytes(content)
    temporary.replace(config)
    return config


def choose_folder(title):
    import tkinter as tk
    from tkinter import filedialog
    try:
        root = tk.Tk()
    except tk.TclError as error:
        raise RuntimeError('Complete first setup in Steam Deck Desktop Mode, or pass --game-dir and --modules-dir.') from error
    root.withdraw()
    try:
        return filedialog.askdirectory(title=title, parent=root)
    finally:
        root.destroy()


def error_dialog(text):
    print(text, file=sys.stderr)
    if os.environ.get('DISPLAY') or os.environ.get('WAYLAND_DISPLAY'):
        try:
            import tkinter as tk
            from tkinter import messagebox
            root = tk.Tk()
            root.withdraw()
            messagebox.showerror(NAME, text, parent=root)
            root.destroy()
        except Exception:
            pass


def main():
    import fcntl

    parser = argparse.ArgumentParser(description=f'{NAME} — native Linux / Steam Deck candidate')
    parser.add_argument('--game-dir', type=Path)
    parser.add_argument('--modules-dir', type=Path)
    parser.add_argument('--data-dir', type=Path)
    parser.add_argument('--fps', choices=(30, 60), type=int, default=30,
                        help='presentation cap (default: 30). At 60 the game selects its flip rate.')
    parser.add_argument('--sports-30', action='store_true',
                        help='test Scarlet 1.08 gameplay timing during sports at 30 FPS')
    parser.add_argument('--timeout', type=int, default=0)
    parser.add_argument('--prepare-only', action='store_true')
    parser.add_argument('--self-check', action='store_true')
    parser.add_argument('--no-ui', action='store_true')
    parser.add_argument('--install', action='store_true', help='graphical per-user installation and Steam registration')
    args = parser.parse_args()
    if args.sports_30 and (args.fps != 30 or PROFILE['title_id'] != 'CUSA14173'):
        parser.error('--sports-30 requires Scarlet and --fps 30')
    if args.install:
        from deck_install import graphical_install
        graphical_install(APP, PROFILE)
        return 0
    if args.timeout < 0:
        parser.error('timeout must be nonnegative')
    exe = APP / 'bin/theorder-probe'
    if not exe.is_file() or exe.open('rb').read(4) != b'\x7fELF':
        raise RuntimeError('The native Linux runtime is missing. Extract the complete application archive.')
    env = dict(os.environ)
    env.pop('DOAX3_SCARLET_SPORTS_30', None)
    env['LD_LIBRARY_PATH'] = str(APP / 'lib')
    env.update(THEORDER_NEURAL='0', THEORDER_UPSCALER='none', THEORDER_OBJECT_MOTION='0',
               THEORDER_ASYNC_SHADERS='1', THEORDER_FPS_LIMIT=str(args.fps), THEORDER_VBLANK_HZ='60',
               THEORDER_NATIVE_LIBRARIES='libSceFiber,ulobjmgr,libSceUlt',
               THEORDER_FILE_TRACE='0', SDL_APP_ID=PROFILE['slug'])
    if args.fps == 30:
        env['THEORDER_FLIP_RATE'] = '1'
    else:
        env.pop('THEORDER_FLIP_RATE', None)
    for name in ('THEORDER_PAD_FILE', 'THEORDER_PAD_REPLAY', 'THEORDER_RESTART_COMMAND',
                 'THEORDER_NR_DUMP_TRIGGER', 'THEORDER_CAPTURE_TRIGGER', 'THEORDER_FRAME_DUMP_TRIGGER'):
        env.pop(name, None)
    if args.self_check:
        import tkinter as tk
        tcl_version = tk.Tcl().call('info', 'patchlevel')
        cpu = subprocess.run([str(exe), '--cpu-features'], env=env, capture_output=True, text=True, timeout=20)
        print(json.dumps({'platform': platform.platform(), 'machine': platform.machine(),
                          'native_elf': True, 'cpu_exit': cpu.returncode, 'cpu': cpu.stdout.strip(),
                          'cpu_stderr': cpu.stderr.strip(), 'tcl_version': tcl_version,
                          'runtime_sha256': sha256(exe)}, indent=2))
        return cpu.returncode
    data = (args.data_dir or Path(os.environ.get('XDG_DATA_HOME', Path.home() / '.local/share')) / PROFILE['slug']).resolve()
    data.mkdir(parents=True, exist_ok=True)
    locations_file = data / 'locations.json'
    locations = json.loads(locations_file.read_text()) if locations_file.is_file() else {}
    from deck_install import discover_inputs
    discovered_game, discovered_modules = discover_inputs(APP, PROFILE)
    game = args.game_dir or (Path(locations['game']) if locations.get('game') else discovered_game)
    if game is None and not args.no_ui:
        selected = choose_folder(f'{NAME} {PROFILE["version"]} — choose the game folder containing eboot.bin')
        game = Path(selected) if selected else None
    if game is None:
        raise RuntimeError(f'Choose your merged {PROFILE["name"]} {PROFILE["version"]} game folder, or pass --game-dir PATH.')
    game = game.resolve()
    from prepare import prepare, read_sfo
    from link_modules import link
    sfo = read_sfo(game / 'sce_sys/param.sfo') or {}
    if (sfo.get('TITLE_ID'), sfo.get('APP_VER')) != (PROFILE['title_id'], PROFILE['version']):
        raise RuntimeError(f'This candidate needs the merged {PROFILE["name"]} {PROFILE["title_id"]} version {PROFILE["version"]} game folder.')
    modules_dir = args.modules_dir or (Path(locations['modules']) if locations.get('modules') else discovered_modules or APP / 'sys_modules')
    if not all((modules_dir / name).is_file() for name in MODULE_NAMES) and not args.no_ui:
        selected = choose_folder('Choose your sys_modules folder: libSceFiber, ulobjmgr and libSceUlt')
        if selected:
            modules_dir = Path(selected)
    modules_dir = modules_dir.resolve()
    inputs = [exe, game / 'eboot.bin', game / 'sce_sys/param.sfo',
              game / 'sce_module/libc.prx', game / 'sce_module/libSceFios2.prx',
              *[modules_dir / name for name in MODULE_NAMES], APP / 'share/content.bin', APP / 'share/patches.bin']
    for path in inputs:
        if not path.is_file():
            raise RuntimeError(f'Missing required file: {path}')
    image = data / 'runtime'
    user = data / 'user'
    image.mkdir(exist_ok=True)
    user.mkdir(exist_ok=True)
    with (image / 'candidate.lock').open('a+b') as lock:
        try:
            fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise RuntimeError(f'{NAME} is already preparing or running.') from None
        fingerprint = {str(path): sha256(path) for path in inputs}
        if args.sports_30:
            if fingerprint[str(game / 'eboot.bin')] != 'bfa30d5cdbe22f919a6e4f5589b94ed19bd20cb7ffa0addfdda84bfb0738b88e':
                raise RuntimeError('Sports timing requires the matching Scarlet 1.08 executable.')
            env['DOAX3_SCARLET_SPORTS_30'] = '1'
            env['THEORDER_DOAX3_ATLAS_CLEAR'] = '1'
        manifest = image / 'candidate.json'
        previous = json.loads(manifest.read_text()) if manifest.is_file() else {}
        linked = image / 'boot-linked.bin'
        if (previous.get('inputs') != fingerprint or not linked.is_file() or
                previous.get('linked_sha256') != sha256(linked)):
            prepare(game, image)
            link(game, image, ['libc.prx', 'libSceFios2.prx', *[str(modules_dir / name) for name in MODULE_NAMES]])
            (image / 'boot.bin').unlink()
            manifest.write_text(json.dumps({'inputs': fingerprint, 'linked_sha256': sha256(linked)}, indent=2))
        locations_file.write_text(json.dumps({'game': str(game), 'modules': str(modules_dir)}, indent=2))
        config = graphics_config(user, args.sports_30)
        if args.prepare_only:
            print(f'Prepared native {NAME}: {linked}')
            return 0
        env.update(THEORDER_GAME_DIR=str(game), THEORDER_DATA_DIR=str(image),
                   THEORDER_USER_DIR=str(user), THEORDER_GPU_USER_DIR=str(user),
                   THEORDER_CONFIG=str(config))
        if (game / 'addcont').is_dir():
            env['THEORDER_ADDON_DIR'] = str(game / 'addcont')
        else:
            env.pop('THEORDER_ADDON_DIR', None)
        logs = data / 'logs' / datetime.now().strftime('%Y%m%d-%H%M%S')
        logs.mkdir(parents=True)
        command = [str(exe), str(linked), '--content-profile', str(APP / 'share/content.bin'),
                   '--patches', str(APP / 'share/patches.bin'), '--app0', str(game),
                   '--user', str(user), '--timeout', str(args.timeout)]
        print(f'{NAME} native Linux — {args.fps} FPS cap. Logs: {logs}', flush=True)
        with (logs / 'stdout.log').open('wb') as stdout, (logs / 'stderr.log').open('wb') as stderr:
            result = subprocess.call(command, env=env, cwd=APP, stdout=stdout, stderr=stderr)
        (logs / 'result.json').write_text(json.dumps({'exit_code': result, 'command': command,
            'runtime_sha256': sha256(exe), 'linked_sha256': sha256(linked), 'neural': False,
            'frame_generation': False, 'fps_limit': args.fps, 'sports_30': args.sports_30,
            'timeout': args.timeout}, indent=2))
        if result:
            message = f'{NAME} stopped with code {result}. Logs: {logs}'
            if args.no_ui:
                print(message, file=sys.stderr)
            else:
                error_dialog(message)
        return result


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, ValueError) as error:
        error_dialog(str(error))
        raise SystemExit(1)
