# XbSymbolDatabase (Cxbx-Reloaded) — OOVPA signature data

Source: https://github.com/Cxbx-Reloaded/XbSymbolDatabase, commit 20eced5
(fetched 2026-12-01 into ~/DevWork/borrow/sweep-2026-12-01, copied unchanged).
Ant approved its use, in this folder only, on 2026-12-01.

What is here:

- `src/OOVPADatabase/`: the OOVPA signature database (`*.inl`, `*_OOVPA.c`,
  `OOVPA_databases.h`) and its macro header `OOVPA.h`.
- `include/xref/`: the xref index lists (`list_xref.h`, `*.def`).

Two licences, kept as the files say (`SPDX-License-Identifier` in each):

- **ODbL-1.0** — the signature data: every `.inl`, `*_OOVPA.c`,
  `OOVPA_databases.h` and the xref lists. Open Data Commons Open Database
  License 1.0, text in `LICENSES/ODbL-1.0.txt` at the repository root.
  Contains information from XbSymbolDatabase
  (https://github.com/Cxbx-Reloaded/XbSymbolDatabase), which is made
  available under the Open Database License
  (https://opendatacommons.org/licenses/odbl/1-0/).
- **MIT** — `OOVPA.h` (the scanner's macro header, (c) 2002 Aaron Robinson,
  2017 PatrickvL, 2017 RadWolfie) and the scanner library this repository
  does not copy; notice in `LICENSE-MIT-scanner.txt`.

Never relabel the data MIT. AntBox does not compile or run any of it:
`tools/xdk/oovpa_read.py` reads the macros as text, and
`tools/xdk/oovpa_match.py` is AntBox's own matcher, written from the
scanner's behaviour (libXbSymbolDatabase.c and, for DirectSound's manual
pass, manual_dsound.h, MIT). `tools/xdk/ltcg.py` reads the calling
conventions the `__LTCG_` names spell out; what it prints is
ODbL-1.0-derived too, and none of it is stored in the repository.

ODbL is share-alike for databases. Anything AntBox derives from this data —
names it finds with the OOVPA matcher, and any signature table signed from
those names (`tools/xdk/sign.py` marks it) — is a Derivative Database: it
carries "ODbL-1.0-derived" and stays under ODbL, separate from the MIT
tables in `xdk/`. Names in a game's recompiled code produced from such a
match are a Produced Work (ODbL 4.3): they need the notice above, not the
licence itself.
