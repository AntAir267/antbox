"""tools/xdk/pb_writers.py: the report's reader and the grouping of writers."""
from tools.xdk import pb_writers as P

REPORT = """# pb_writers flip=600 from=100 faults=1234 helper=10 host=2 pages=40
# hostpc memset+0x10 2
writer,kind,class,headers,words
untracked,reread,draw,5,10
host,fresh,sync,2,2
0x000E8A40,fresh,vconst,100,1000
0x000E8A40,reread,vconst,1,10
0x000EDE00,fresh,draw,50,300
0x00020000,fresh,draw,30,200
0x00020000,fresh,rstate,40,80
0x000E9000,fresh,tex,10,20
0x00099000,fresh,tex,4,8
0x00012345,incall,draw,7,70
"""

NAMES = {0x000E8A40: ("D3DDevice_SetVertexShaderConstant", "D3D8"),
         0x00099000: ("XGSwizzleRect", "XGRAPHC")}


def section_of(va):
    return "D3D" if 0x000E8000 <= va < 0x000EF000 else ".text"


def test_read_and_group(tmp_path):
    p = tmp_path / "r.csv"
    p.write_text(REPORT)
    meta, rows = P.read_report(str(p))
    assert meta["flip"] == "600" and meta["faults"] == "1234"
    assert len(rows) == 10
    s = P.summarize(rows, NAMES, section_of)
    c = s["classes"]
    assert c["vconst"]["groups"]["d3d"]["words"] == 1010
    assert c["draw"]["groups"]["d3d-sec"]["words"] == 300
    assert c["draw"]["groups"]["game"]["words"] == 200
    assert c["draw"]["groups"]["untracked"]["words"] == 10
    assert c["tex"]["groups"]["lib"]["words"] == 8
    assert c["tex"]["groups"]["d3d-sec"]["words"] == 20
    assert c["sync"]["groups"]["host"]["headers"] == 2
    assert c["all"]["total"]["words"] == 1010 + 300 + 200 + 80 + 10 + 20 + 8 + 2
    assert s["incall"]["draw"]["words"] == 70          # not in the totals
    assert s["reread"]["d3d"]["words"] == 10
    assert s["writers"][0]["name"] == "D3DDevice_SetVertexShaderConstant"
    text = P.render(s, meta)
    assert "vconst" in text and "D3DDevice_SetVertexShaderConstant" in text


def test_read_reports_sums(tmp_path):
    a = tmp_path / "a.csv"
    b = tmp_path / "b.csv"
    a.write_text(REPORT)
    b.write_text(REPORT.replace("flip=600", "flip=300"))
    meta, rows = P.read_reports([str(a), str(b)])
    assert meta["flip"] == "900" and meta["runs"] == "2" and meta["faults"] == "2468"
    s = P.summarize(rows, NAMES, section_of)
    assert s["classes"]["vconst"]["groups"]["d3d"]["words"] == 2020


def test_load_names_first_wins(tmp_path):
    a = tmp_path / "a.json"
    b = tmp_path / "b.json"
    a.write_text('{"functions": {"0x00001000": {"name": "D3D_A", "lib": "D3D8"}}}')
    b.write_text('{"functions": {"0x00001000": {"name": "D3D_B", "lib": "D3D8"},'
                 ' "0x00002000": {"name": "XG_C", "lib": "XGRAPHC"}}}')
    n = P.load_names([str(a), str(b)])
    assert n[0x1000] == ("D3D_A", "D3D8") and n[0x2000] == ("XG_C", "XGRAPHC")
