import hashlib
import json
from pathlib import Path
import sys

import psarc

TITLE_ID = 'BCUS98232'
LANGUAGE_TABLE = f'/WAD/PS3_BE/LANGS_{TITLE_ID}.TXT'
TABLE_ARCHIVE = 'GAME.PSARC'
CONSOLE_LANGUAGE_MAX = 19
LANGUAGE_NAMES = {
    0: '日本語', 1: 'English (US)', 2: 'Français', 3: 'Español', 4: 'Deutsch', 5: 'Italiano',
    6: 'Nederlands', 7: 'Português (Portugal)', 8: 'Русский', 9: '한국어', 10: '中文 (繁體)',
    11: '中文 (简体)', 12: 'Suomi', 13: 'Svenska', 14: 'Dansk', 15: 'Norsk', 16: 'Polski',
    17: 'Português (Brasil)', 18: 'English (UK)', 19: 'Türkçe',
}
ENTER_BUTTONS = ('cross', 'circle')
SYSDATA_HEADER = bytes((0, 0, 0, 1))
TEXT_LANGUAGE = 0x1C
VOICE_LANGUAGE = 0x1D
MOD_FILE = 'mod.json'
STAMP_FILE = 'stamp.json'


def game_usrdirs(game_dir):
    if not game_dir:
        return []
    game_dir = Path(game_dir)
    candidates = [game_dir / 'hdd0/game' / TITLE_ID / 'USRDIR', game_dir / 'disc/PS3_GAME/USRDIR']
    return [d for d in candidates if d.is_dir()]


def find_file(name, folders):
    for folder in folders:
        path = Path(folder) / name
        if path.is_file():
            return path
    return None


def language_table(game_dir, mod_dirs=()):
    source = find_file(TABLE_ARCHIVE, [*mod_dirs, *game_usrdirs(game_dir)])
    if not source:
        return []
    try:
        text = psarc.Psarc(source).read(LANGUAGE_TABLE).decode('utf-8', errors='replace')
    except (OSError, KeyError, ValueError):
        return []
    table = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0].isdigit():
            table.append((int(parts[0]), parts[1], parts[2]))
    return table


def available_languages(game_dir, mod_dirs=()):
    folders = [*mod_dirs, *game_usrdirs(game_dir)]
    return [(lang, LANGUAGE_NAMES.get(lang, code)) for lang, code, archive in language_table(game_dir, mod_dirs)
            if lang <= CONSOLE_LANGUAGE_MAX and find_file(f'{archive}.PSARC', folders)]


def apply_language(savedata_dir, language):
    path = Path(savedata_dir) / f'{TITLE_ID}-SYSDATA' / 'SAVEDATA'
    try:
        data = bytearray(path.read_bytes())
    except FileNotFoundError:
        return '[launcher] idioma: sem save de sistema ainda; o jogo usa o idioma do console na primeira partida'
    if len(data) <= VOICE_LANGUAGE or data[:4] != SYSDATA_HEADER:
        return f'[launcher] idioma: {path} tem formato inesperado; nada foi alterado'
    if data[TEXT_LANGUAGE] == language and data[VOICE_LANGUAGE] == language:
        return f'[launcher] idioma: o save de sistema já está em {LANGUAGE_NAMES.get(language, language)}'
    data[TEXT_LANGUAGE] = data[VOICE_LANGUAGE] = language
    path.write_bytes(bytes(data))
    return f'[launcher] idioma: save de sistema ajustado para {LANGUAGE_NAMES.get(language, language)}'


def read_mod(folder, builtin):
    folder = Path(folder)
    meta = {}
    try:
        meta = json.loads((folder / MOD_FILE).read_text(encoding='utf-8'))
    except FileNotFoundError:
        pass
    except (OSError, ValueError):
        meta = {'description': f'{MOD_FILE} inválido; só os arquivos da pasta são usados'}
    if not isinstance(meta, dict):
        meta = {}
    patches = meta.get('psarc_patches')
    return {'id': folder.name, 'path': folder, 'builtin': builtin,
            'name': str(meta.get('name') or folder.name), 'description': str(meta.get('description') or ''),
            'patches': patches if isinstance(patches, dict) else {}}


def list_mods(builtin_dir, user_dir):
    mods = []
    for root, builtin in ((builtin_dir, True), (user_dir, False)):
        if root and Path(root).is_dir():
            mods += [read_mod(d, builtin) for d in sorted(Path(root).iterdir())
                     if d.is_dir() and not d.name.startswith('.')]
    return mods


def as_ops(spec):
    return spec if isinstance(spec, list) else [spec]


def apply_ops(data, ops):
    for op in ops:
        if 'text' in op:
            data = str(op['text']).encode('utf-8')
        elif 'insert_after' in op and 'line' in op:
            eol = b'\r\n' if b'\r\n' in data else b'\n'
            anchor, line = str(op['insert_after']).encode('utf-8'), str(op['line']).encode('utf-8')
            lines = data.split(eol)
            if line not in lines and anchor in lines:
                lines.insert(lines.index(anchor) + 1, line)
                data = eol.join(lines)
        else:
            raise ValueError(f'receita desconhecida: {op}')
    return data


def recipes(enabled):
    merged = {}
    for mod in reversed(enabled):
        for archive, files in mod['patches'].items():
            if not isinstance(files, dict):
                raise ValueError(f'{mod["id"]}: psarc_patches.{archive} deve ser um objeto')
            for inner, spec in files.items():
                merged.setdefault(archive, {}).setdefault(inner, []).extend(as_ops(spec))
    return merged


def stamp_of(source, ops):
    st = source.stat()
    blob = json.dumps({'source': str(source), 'size': st.st_size, 'mtime': st.st_mtime_ns, 'ops': ops},
                      sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(blob.encode('utf-8')).hexdigest()


def compose_mods(enabled, game_dir, out_dir):
    out_dir = Path(out_dir)
    folders = [m['path'] for m in enabled]
    lines = []
    merged = recipes(enabled)
    stamps_path = out_dir / STAMP_FILE
    try:
        stamps = json.loads(stamps_path.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        stamps = {}
    for archive, files in merged.items():
        source = find_file(archive, [*folders, *game_usrdirs(game_dir)])
        if not source:
            raise ValueError(f'mods: {archive} não foi encontrado no jogo nem nos mods')
        stamp = stamp_of(source, files)
        target = out_dir / archive
        if stamps.get(archive) == stamp and target.is_file():
            lines.append(f'[launcher] mods: {archive} já gerado')
            continue
        src = psarc.Psarc(source)
        replace = {inner: apply_ops(src.read(inner), ops) for inner, ops in files.items()}
        psarc.write(src, target, replace)
        stamps[archive] = stamp
        lines.append(f'[launcher] mods: {archive} gerado com {len(replace)} arquivo(s) alterado(s)')
    if merged:
        out_dir.mkdir(parents=True, exist_ok=True)
        stamps_path.write_text(json.dumps(stamps, indent=1) + '\n', encoding='utf-8')
    return ([out_dir] if merged else []) + folders, lines


def prepare(options, game_dir, savedata_dir, builtin_dir, user_dir, out_dir):
    env, lines = {}, []
    if options['language'] != 'auto':
        language = int(options['language'])
        env['PS3_SYS_LANG'] = str(language)
        lines.append(apply_language(savedata_dir, language))
    if options['enter_button'] != 'cross':
        env['PS3_ENTER_BUTTON'] = options['enter_button']
    by_id = {m['id']: m for m in list_mods(builtin_dir, user_dir)}
    missing = [i for i in options['mods'] if i not in by_id]
    if missing:
        lines.append(f'[launcher] mods ausentes ignorados: {", ".join(missing)}')
    enabled = [by_id[i] for i in options['mods'] if i in by_id]
    if enabled:
        folders, made = compose_mods(enabled, game_dir, out_dir)
        lines += made
        env['PS3_MODS'] = ';'.join(str(f) for f in folders)
        lines.append('[launcher] mods: ' + ', '.join(m['name'] for m in enabled))
    return env, lines


def main(argv):
    if len(argv) < 3 or argv[1] != 'mods':
        print('usage: game_options.py mods <mod id> [<mod id>...]  (prints the PS3_MODS value)', file=sys.stderr)
        return 2
    import settings
    by_id = {m['id']: m for m in list_mods(settings.MODS_BUILTIN_DIR, settings.MODS_USER_DIR)}
    missing = [i for i in argv[2:] if i not in by_id]
    if missing:
        print(f'mods desconhecidos: {", ".join(missing)}', file=sys.stderr)
        return 1
    folders, lines = compose_mods([by_id[i] for i in argv[2:]], settings.GAME_DIR, settings.MODS_GENERATED_DIR)
    for line in lines:
        print(line, file=sys.stderr)
    print(';'.join(str(f) for f in folders))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
