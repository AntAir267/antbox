"""tools/replace_check/check.py: the replacement rule's CI check."""
from pathlib import Path

from tools.replace_check import check as C


def test_the_toolkit_passes_the_rule():
    n, problems = C.check_toolkit()
    assert problems == []
    assert n == 6          # four API fast-path handlers, two host overrides


def _tree(tmp: Path, entries: str, handler_src: str, test_text: str = ""):
    (tmp / "xdk").mkdir()
    (tmp / "src" / "kernel").mkdir(parents=True)
    (tmp / "xdk" / "api_fast.toml").write_text(entries)
    (tmp / "src" / "kernel" / "xbox_api_x.c").write_text(handler_src)
    if test_text:
        (tmp / "t.py").write_text(test_text)
    return C.check_toolkit(tmp, [tmp / "xdk" / "api_fast.toml"])


def test_a_replacement_without_a_test_is_flagged(tmp_path):
    n, p = _tree(tmp_path, '[[function]]\nname = "F"\nhandler = "xbox_api_F"\neffects = "shared"\n',
                 "int xbox_api_F(uint32_t a) { return 0; }\n")
    assert n == 1 and any("no test" in x for x in p)


def test_class_test_and_differential_are_checked(tmp_path):
    entries = ('[[function]]\nname = "F"\nhandler = "xbox_api_F"\neffects = "pure"\ntest = "t.py"\n'
               '[[function]]\nname = "G"\nhandler = "xbox_api_G"\neffects = "regs"\ntest = "t.py"\n'
               'differential = "no: too hard to set up"\n')
    src = "int xbox_api_F(void) { return 0; }\nint xbox_api_G(void) { return 0; }\n"
    n, p = _tree(tmp_path, entries, src, "H = ['xbox_api_F', 'xbox_api_G']  # no harness here\n")
    assert any("effects 'pure'" in x for x in p)
    assert any("does not run the replacement check" in x for x in p)        # F
    assert any("class regs can be run twice" in x for x in p)               # G


def test_an_unlisted_handler_is_flagged(tmp_path):
    entries = ('[[function]]\nname = "F"\nhandler = "xbox_api_F"\neffects = "shared"\ntest = "t.py"\n')
    src = "int xbox_api_F(void) { return 0; }\nint xbox_api_New(uint32_t self)\n{ return 0; }\n"
    n, p = _tree(tmp_path, entries, src, "from tools.replace_check import build\nH = 'xbox_api_F'\n")
    assert n == 2
    assert p == ["src/kernel/xbox_api_x.c: xbox_api_New is a handler no table lists (no effects, no test)"]


def test_a_game_override_without_an_entry_is_flagged(tmp_path):
    g = tmp_path / "game"
    (g / "src").mkdir(parents=True)
    (g / "src" / "recomp_manual.c").write_text(
        "/* if (xbox_va == 0x00012345) return traced_sub_00012345; (an example, a comment) */\n"
        "recomp_func_t recomp_lookup_manual(uint32_t xbox_va)\n{\n"
        "    if (xbox_va == 0x000A1000u) return fast_sqrt;\n"
        "    switch (xbox_va) { case 0x000B2000: return (recomp_func_t)fixed_parse; }\n"
        "    if (0x000C3000u == xbox_va) return rev_form;\n"
        "    return xbox_va == 0x000D4000 ? tern_form : NULL;\n"
        "    return NULL;\n}\n")
    (g / "tests").mkdir()
    (g / "tests" / "sqrt_check.c").write_text(
        '#include "rc.h"\nint fast_sqrt_wrap(void);\nvoid t(rc_case *c) { c->replacement = fast_sqrt_wrap;'
        ' rc_run(c); } /* fast_sqrt */\nvoid fast_sqrt(void);\nint fast_sqrt_wrap(void) { fast_sqrt(); return 1; }\n')
    (g / "replacements.toml").write_text(
        '[[replacement]]\nva = 0x000A1000\nfunction = "fast_sqrt"\neffects = "regs"\n'
        'test = "tests/sqrt_check.c"\n')
    assert C.manual_overrides(g) == {0x000A1000: "fast_sqrt", 0x000B2000: "fixed_parse",
                                     0x000C3000: "rev_form", 0x000D4000: "tern_form"}
    n, p = C.check_game(g)
    assert n == 4
    assert p == ["recomp_lookup_manual: 0x000B2000 -> fixed_parse is not in replacements.toml"
                 " (no effects, no test)",
                 "recomp_lookup_manual: 0x000C3000 -> rev_form is not in replacements.toml"
                 " (no effects, no test)",
                 "recomp_lookup_manual: 0x000D4000 -> tern_form is not in replacements.toml"
                 " (no effects, no test)"]
    assert C.main(["--game", str(g)]) == 1
    assert C.check_game(tmp_path / "nowhere")[1] == [str(tmp_path / "nowhere") + " is not a directory"]


def test_names_and_harness_only_in_comments_do_not_count(tmp_path):
    entries = '[[function]]\nname = "F"\nhandler = "xbox_api_F"\neffects = "shared"\ntest = "t.c"\n'
    (tmp_path / "xdk").mkdir()
    (tmp_path / "src").mkdir()
    (tmp_path / "xdk" / "api_fast.toml").write_text(entries)
    (tmp_path / "src" / "a.c").write_text("int xbox_api_F(void);\n/* int xbox_api_F(void) { } */\n")
    (tmp_path / "t.c").write_text('/* xbox_api_F rc_run( #include "rc.h" */\n')
    n, p = C.check_toolkit(tmp_path, [tmp_path / "xdk" / "api_fast.toml"])
    assert any("does not name xbox_api_F outside its comments" in x for x in p)
    assert any("does not run the replacement check" in x for x in p)
    assert any("not defined under src/" in x for x in p)


def test_main_reports(capsys):
    assert C.main([]) == 0
    assert "every one has its test" in capsys.readouterr().out
