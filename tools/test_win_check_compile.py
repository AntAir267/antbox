"""tools/win/check_compile.py: what the Windows gate must refuse. No Windows compiler needed: the
"compiler" is a script that fails on a file holding the word BROKEN."""
import json
import stat

import pytest

import tools.win.check_compile as cc


@pytest.fixture
def tree(tmp_path, monkeypatch):
    monkeypatch.setattr(cc, 'NOT_WINDOWS', {})
    (tmp_path / 'src').mkdir()
    build = tmp_path / 'build'
    build.mkdir()
    fake = tmp_path / 'fakecc'
    fake.write_text('#!/bin/sh\nfor a; do case "$a" in *.c) f=$a;; -O2) exit 9;; esac; done\n'
                    'grep -q BROKEN "$f" && { echo "$f:1: error: broken" >&2; exit 1; }\nexit 0\n')
    fake.chmod(fake.stat().st_mode | stat.S_IEXEC)

    def make(files, in_db):
        for name, text in files.items():
            (tmp_path / 'src' / name).write_text(text)
        db = [{'directory': str(build), 'file': str(tmp_path / 'src' / n),
               'command': '%s -DA=1 -O2 -MD -MT x.o -MF x.d -o x.o -c %s' % (fake, tmp_path / 'src' / n)}
              for n in in_db]
        (build / 'compile_commands.json').write_text(json.dumps(db))
        return ['--root', str(tmp_path), str(build)]
    return make


def test_command_keeps_flags_and_loses_outputs():
    got = cc.quick('cc -DX -O2 -g -include h.h -MD -MT a.o -MF a.d -o a.o -c a.c'.split())
    assert got == 'cc -DX -include h.h -c a.c -O0 -g0'.split()


def test_clean_tree_passes(tree):
    assert cc.main(tree({'a.c': 'int a;'}, ['a.c'])) == 0


def test_a_compile_error_fails(tree, capsys):
    assert cc.main(tree({'a.c': 'int a;', 'b.c': 'BROKEN'}, ['a.c', 'b.c'])) == 1
    assert 'FAIL src/b.c' in capsys.readouterr().out


def test_the_same_command_in_two_builds_is_run_in_both(tree, tmp_path):
    """'-I.' is another folder in each build, so one of the two can fail alone."""
    args = tree({'a.c': 'int a;'}, ['a.c'])
    other = tmp_path / 'build2'
    other.mkdir()
    db = json.loads((tmp_path / 'build' / 'compile_commands.json').read_text())
    db[0]['directory'] = str(other)
    (other / 'compile_commands.json').write_text(json.dumps(db))
    assert len(cc.load([args[-1], str(other)], str(tmp_path))) == 2


def test_a_file_no_build_compiles_fails(tree, capsys):
    assert cc.main(tree({'a.c': 'int a;', 'b.c': 'int b;'}, ['a.c'])) == 1
    assert 'src/b.c: no Windows build' in capsys.readouterr().out


def test_an_excused_file_passes_and_a_stale_excuse_fails(tree, monkeypatch):
    args = tree({'a.c': 'int a;', 'b.c': 'int b;'}, ['a.c'])
    monkeypatch.setattr(cc, 'NOT_WINDOWS', {'src/b.c': 'Linux only'})
    assert cc.main(args) == 0
    monkeypatch.setattr(cc, 'NOT_WINDOWS', {'src/b.c': 'Linux only', 'src/a.c': 'wrong'})
    assert cc.main(args) == 1


def test_an_empty_database_fails(tree):
    assert cc.main(tree({}, [])) == 1
