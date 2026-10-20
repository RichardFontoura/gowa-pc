import json
import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'launcher'))
import game_options
import psarc
import settings

PORT = Path(__file__).resolve().parents[1]
LANGS = b'1 en ENGLISH\r\n2 fr FRENCH\r\n8 ru RUSSIAN\r\n17 pt-br BR_PORTUGUESE\r\n21 es-la LA_SPANISH\r\n-extraVRAM\r\n'
BOOT = b'0,3,4\r\n'


def game_archive(extra=()):
    return psarc.build([(game_options.LANGUAGE_TABLE, LANGS), ('/INTRO/BOOT_BCUS98232.TXT', BOOT),
                        ('/INTRO/BOOT0.GTF', bytes(range(256)) * 700), *extra], block_size=4096)


class PsarcTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_round_trip_and_replace(self):
        noise = os.urandom(10000)
        src = self.dir / 'A.PSARC'
        src.write_bytes(psarc.build([('/X/NOISE.BIN', noise), ('/X/TEXT.TXT', b'abc' * 5000), ('/X/EMPTY', b'')],
                                    block_size=4096))
        archive = psarc.Psarc(src)
        self.assertEqual(archive.names, ['/X/NOISE.BIN', '/X/TEXT.TXT', '/X/EMPTY'])
        self.assertEqual(archive.read('/x/noise.bin'), noise)
        self.assertEqual(archive.read('/X/TEXT.TXT'), b'abc' * 5000)
        self.assertEqual(archive.read('/X/EMPTY'), b'')
        out = self.dir / 'out/B.PSARC'
        psarc.write(archive, out, {'/X/TEXT.TXT': b'', '/X/EMPTY': b'filled'})
        result = psarc.Psarc(out)
        self.assertEqual(result.read('/X/NOISE.BIN'), noise)
        self.assertEqual(result.read('/X/TEXT.TXT'), b'')
        self.assertEqual(result.read('/X/EMPTY'), b'filled')
        self.assertEqual(result.entries[1][0], archive.entries[1][0])

    def test_missing_entry(self):
        src = self.dir / 'A.PSARC'
        src.write_bytes(psarc.build([('/A', b'a')]))
        with self.assertRaises(KeyError):
            psarc.Psarc(src).read('/B')


class GameOptionsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.game = self.root / 'game'
        self.usrdir = self.game / 'disc/PS3_GAME/USRDIR'
        self.usrdir.mkdir(parents=True)
        (self.usrdir / 'GAME.PSARC').write_bytes(game_archive())
        for name in ('ENGLISH.PSARC', 'RUSSIAN.PSARC'):
            (self.usrdir / name).write_bytes(b'')
        self.saves = self.root / 'savedata'
        self.user_mods = self.root / 'mods'
        self.generated = self.root / 'generated'

    def tearDown(self):
        self.tmp.cleanup()

    def write_sysdata(self, header=game_options.SYSDATA_HEADER):
        path = self.saves / f'{game_options.TITLE_ID}-SYSDATA/SAVEDATA'
        path.parent.mkdir(parents=True, exist_ok=True)
        data = bytearray(4096)
        data[:4] = header
        data[game_options.TEXT_LANGUAGE] = data[game_options.VOICE_LANGUAGE] = 1
        path.write_bytes(bytes(data))
        return path

    def test_languages_follow_the_table_and_the_archives_present(self):
        self.assertEqual(game_options.available_languages(self.game), [(1, 'English (US)'), (8, 'Русский')])
        mod = self.user_mods / 'ptbr'
        mod.mkdir(parents=True)
        (mod / 'BR_PORTUGUESE.PSARC').write_bytes(b'')
        self.assertIn((17, 'Português (Brasil)'), game_options.available_languages(self.game, [mod]))
        self.assertEqual(game_options.available_languages(None), [])

    def test_language_goes_into_the_system_save(self):
        self.assertIn('sem save', game_options.apply_language(self.saves, 8))
        path = self.write_sysdata()
        self.assertIn('ajustado', game_options.apply_language(self.saves, 8))
        data = path.read_bytes()
        self.assertEqual((data[game_options.TEXT_LANGUAGE], data[game_options.VOICE_LANGUAGE]), (8, 8))
        self.assertEqual(len(data), 4096)
        self.assertIn('já está', game_options.apply_language(self.saves, 8))
        path = self.write_sysdata(header=b'\0\0\0\2')
        self.assertIn('inesperado', game_options.apply_language(self.saves, 8))
        self.assertEqual(path.read_bytes()[game_options.TEXT_LANGUAGE], 1)

    def test_skip_intro_recipe_builds_an_archive_from_the_disc(self):
        mods = game_options.list_mods(PORT / 'mods', self.user_mods)
        skip = next(m for m in mods if m['id'] == 'skip-intro')
        folders, lines = game_options.compose_mods([skip], self.game, self.generated)
        self.assertEqual(folders, [self.generated, skip['path']])
        built = psarc.Psarc(self.generated / 'GAME.PSARC')
        original = psarc.Psarc(self.usrdir / 'GAME.PSARC')
        self.assertEqual(built.read('/INTRO/BOOT_BCUS98232.TXT'), b'')
        self.assertEqual(built.read('/INTRO/BOOT0.GTF'), original.read('/INTRO/BOOT0.GTF'))
        self.assertIn('gerado', lines[0])
        _, lines = game_options.compose_mods([skip], self.game, self.generated)
        self.assertIn('já gerado', lines[0])

    def test_recipes_apply_lowest_priority_first(self):
        for name, spec in (('first', {'insert_after': '1 en ENGLISH', 'line': '17 pt-br BR_PORTUGUESE'}),
                           ('second', {'text': '1 en ENGLISH\r\n'})):
            folder = self.user_mods / name
            folder.mkdir(parents=True)
            (folder / 'mod.json').write_text(json.dumps(
                {'name': name, 'psarc_patches': {'GAME.PSARC': {game_options.LANGUAGE_TABLE: spec}}}))
        mods = {m['id']: m for m in game_options.list_mods(None, self.user_mods)}
        game_options.compose_mods([mods['first'], mods['second']], self.game, self.generated)
        table = psarc.Psarc(self.generated / 'GAME.PSARC').read(game_options.LANGUAGE_TABLE)
        self.assertEqual(table, b'1 en ENGLISH\r\n17 pt-br BR_PORTUGUESE\r\n')

    def test_prepare_sets_the_environment(self):
        self.write_sysdata()
        options = {'language': '8', 'enter_button': 'circle', 'mods': ['skip-intro', 'gone']}
        env, lines = game_options.prepare(options, self.game, self.saves, PORT / 'mods', self.user_mods,
                                          self.generated)
        self.assertEqual(env['PS3_SYS_LANG'], '8')
        self.assertEqual(env['PS3_ENTER_BUTTON'], 'circle')
        self.assertEqual(env['PS3_MODS'].split(';'), [str(self.generated), str(PORT / 'mods/skip-intro')])
        self.assertTrue(any('gone' in line for line in lines))
        env, _ = game_options.prepare(dict(settings.GAME_OPTIONS), self.game, self.saves, PORT / 'mods',
                                      self.user_mods, self.generated)
        self.assertEqual(env, {})

    def test_settings_validate_game_options(self):
        data = settings.validate({'version': settings.VERSION})
        self.assertEqual(data['game'], settings.GAME_OPTIONS)
        data = settings.validate({'version': settings.VERSION, 'game': {'language': '17'}})
        self.assertEqual(data['game'], {'language': '17', 'enter_button': 'cross', 'mods': []})
        for bad in ({'language': '20'}, {'language': 8}, {'enter_button': 'square'}, {'mods': ['a/b']},
                    {'mods': ['a', 'a']}, {'unknown': 1}):
            with self.assertRaises(ValueError):
                settings.validate({'version': settings.VERSION, 'game': bad})


if __name__ == '__main__':
    unittest.main()
