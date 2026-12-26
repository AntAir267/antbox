# Sourced by tools/ci/stub.sh and win.sh, from the clone's root: sets and exports PYTHON. PYTHON if
# set, else python3 when it has capstone, else the clone's .venv, made from a local wheelhouse
# (STUB_WHEELS, default ~/.local/share/arr-wheels) when there is one; exits 1 when there is none.
has_capstone() { "$1" -c 'import capstone' 2>/dev/null; }
if [[ -z "${PYTHON:-}" ]]; then
    if has_capstone python3; then
        PYTHON=python3
    else
        if ! { [[ -x .venv/bin/python3 ]] && has_capstone .venv/bin/python3; }; then
            WH="${STUB_WHEELS:-$HOME/.local/share/arr-wheels}"
            [[ -d "$WH" ]] || { echo "FAIL (no Python with capstone: apt python3-capstone)"; exit 1; }
            rm -rf .venv
            python3 -m venv .venv
            .venv/bin/pip install -q --no-index --find-links "$WH" capstone
        fi
        PYTHON="$ROOT/.venv/bin/python3"
    fi
fi
export PYTHON
