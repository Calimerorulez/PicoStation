#!/usr/bin/env python3
"""Cross-language test: Canonical config.ini CRC32 + rev + keys, C <-> Python.

1. Python core.save_config_ini -> C pmValidateCfgCrc + CRC32 bit-identical + rev.
2. C emits canonical config.ini -> Python core.load_config_ini reads all keys.
3. Old config.ini (no rev/crc32/theme/save_target) backward compatible.
"""
import subprocess, sys, tempfile, os, zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "picomanager"))
import core  # noqa

CLI = os.environ.get("CFG_CRC_CLI", str(Path(tempfile.gettempdir()) / "opencode" / "cfg_crc_cli"))
fails = 0
def check(cond, msg):
    global fails
    print(("ok: " if cond else "FAIL: ") + msg)
    if not cond: fails += 1

def canonical_body(cfg):
    return core._cfg_canonical_body(cfg)

def cli(*args):
    return subprocess.run([CLI, *args], capture_output=True, text=True, check=True).stdout

def main():
    d = Path(tempfile.mkdtemp())

    # ---- 1. Python -> C (default snow=1, then snow=2, snow=0, clamps) ----
    cfg = core.MenuConfigData()
    cfg.snow = 2
    cfg.latest = "2.9"
    core.save_config_ini(d, cfg)
    text = (d / "config.ini").read_text(encoding="utf-8")
    crc_py = zlib.crc32(canonical_body(cfg).encode()) & 0xFFFFFFFF
    rev_py = cfg.rev
    out = cli(str(d / "config.ini"))
    kv = dict(l.split("=", 1) for l in out.splitlines() if "=" in l)
    valid_c = int(kv["CRCVALID"])
    rev_c = int(kv["rev"])
    snow_c = int(kv["snow"])
    latest_c = kv["latest"]
    check(valid_c == 1, "C pmValidateCfgCrc == 1 (CRC32 identical bit-a-bit)")
    check(("crc32=0x%08X" % crc_py) in text, f"crc32 field == canonical crc32 0x{crc_py:08X}")
    check(rev_py == rev_c, f"rev match py={rev_py} c={rev_c}")
    check(snow_c == 2 and "snow=2\n" in text, f"snow=2 match py={cfg.snow} c={snow_c}")
    check(latest_c == "2.9" and "latest=2.9\n" in text, f"latest=2.9 match py={cfg.latest} c={latest_c}")
    check("crc32=0x%08X" % crc_py in text, "config.ini has crc32")
    check("rev=" in text and "theme=" in text and "save_target=" in text, "new keys present")

    # python reload own
    c2 = core.load_config_ini(d)
    check(c2.rev == rev_py and c2.crc32 == crc_py and c2.snow == 2 and c2.latest == "2.9", "python reload rev+crc32+snow=2+latest=2.9")

    # save_config_ini with empty latest preserves on-disk latest
    c_keep = core.MenuConfigData(snow=0, latest="")
    core.save_config_ini(d, c_keep)
    c_keep_reload = core.load_config_ini(d)
    check(c_keep_reload.latest == "2.9" and c_keep_reload.snow == 0, "save_config_ini preserves on-disk latest=2.9")

    # snow=0, snow=1 and clamp tests (9 -> 2, -1 -> 0)
    for raw_v, exp_v in ((0, 0), (1, 1), (9, 2), (-1, 0)):
        cfg_s = core.MenuConfigData(snow=raw_v)
        ds = Path(tempfile.mkdtemp())
        core.save_config_ini(ds, cfg_s)
        cs = core.load_config_ini(ds)
        outs = cli(str(ds / "config.ini"))
        vs = int([l.split("=")[1] for l in outs.splitlines() if l.startswith("CRCVALID=")][0])
        ss = int([l.split("=")[1] for l in outs.splitlines() if l.startswith("snow=")][0])
        check(vs == 1 and cs.snow == exp_v and ss == exp_v, f"snow clamp {raw_v}->{exp_v} (crc ok, py={cs.snow}, c={ss})")

    # ---- 2. C -> Python ----
    ct = Path(tempfile.mkdtemp()) / "config.ini"
    subprocess.run([CLI, "--emit", str(ct)], check=True)
    c3 = core.load_config_ini(ct.parent)
    check(c3.rev == 7, "C emit rev=7 read by python")
    check(c3.theme == 0 and c3.save_target == 1 and c3.opt_overclock == 1 and c3.autostart == 0 and c3.ppskin == 0, "C emit keys read by python")
    check(c3.snow == 2, "C emit snow=2 read by python")
    check(c3.latest == "2.9", "C emit latest=2.9 read by python")
    check(c3.style == 0 and c3.screensaver == 60 and c3.lang == 8, "C emit classic keys read by python")

    # ---- 3. old config.ini ----
    old = Path(tempfile.mkdtemp())
    (old / "config.ini").write_text(
        "background=080828\nframe=3141C5\nfilelist=222662\ncursor=4C5EF0\ntext=FFFFFF\n"
        "style=1\nwallpaper=0\nactopen=14\nactback=13\nlang=8\nscreensaver=30\n", encoding="utf-8")
    c4 = core.load_config_ini(old)
    check(c4.rev == 0 and c4.crc32 == 0, "old ini rev/crc32 defaults 0")
    check(c4.theme == 0 and c4.save_target == 0 and c4.opt_overclock == 1 and c4.opt_edc == 1 and c4.opt_bootsector == 1, "old ini new-key defaults")
    check(c4.snow == 1, "old ini without snow defaults to 1 (Christmas)")
    check(c4.style == 1 and c4.screensaver == 30, "old ini classic keys preserved")

    for legacy_v in (0, 1):
        old_s = Path(tempfile.mkdtemp())
        (old_s / "config.ini").write_text(
            "background=080828\nframe=3141C5\nfilelist=222662\ncursor=4C5EF0\ntext=FFFFFF\n"
            f"style=0\nwallpaper=0\nactopen=14\nactback=13\nlang=8\nscreensaver=60\nsnow={legacy_v}\n",
            encoding="utf-8")
        cl = core.load_config_ini(old_s)
        check(cl.snow == legacy_v, f"legacy ini explicit snow={legacy_v} preserved")

    # ---- 4. One-shot seasonal promotion via latest= (Python + C) ----
    # (a) 2.8 ini without latest= and snow=1 -> promote to snow=2, latest=2.9
    # (b) latest=2.8 and snow=0 -> promote to snow=2, latest=2.9
    # (c) latest=2.9 and snow=0 -> preserve snow=0, latest=2.9
    # (d) latest=2.9 and snow=1 -> preserve snow=1, latest=2.9
    cases = [
        ("a_no_latest_snow1", None, 1, True, 2, "2.9"),
        ("b_latest28_snow0", "2.8", 0, True, 2, "2.9"),
        ("c_latest29_snow0", "2.9", 0, False, 0, "2.9"),
        ("d_latest29_snow1", "2.9", 1, False, 1, "2.9"),
    ]
    for name, in_latest, in_snow, exp_prom, exp_snow, exp_latest in cases:
        dc = Path(tempfile.mkdtemp())
        cfg_in = core.MenuConfigData(snow=in_snow, latest=in_latest or "")
        core.save_config_ini(dc, cfg_in)
        if in_latest is None:
            raw = (dc / "config.ini").read_text(encoding="utf-8")
            raw = "\n".join(l for l in raw.splitlines() if not l.startswith("latest=")) + "\n"
            (dc / "config.ini").write_bytes(raw.encode("utf-8"))
        # Python check
        cp = core.load_config_ini(dc)
        py_prom = core.apply_release_season_default(cp)
        check(py_prom == exp_prom and cp.snow == exp_snow and cp.latest == exp_latest,
              f"PY promote {name}: prom={py_prom} snow={cp.snow} latest={cp.latest}")
        # C check via cfg_crc_cli --promote
        out_ini = dc / "promoted.ini"
        pout = cli("--promote", str(dc / "config.ini"), str(out_ini))
        pkv = dict(l.split("=", 1) for l in pout.splitlines() if "=" in l)
        c_prom = int(pkv["PROMOTED"]) == 1
        c_valid = int(pkv["CRCVALID"]) == 1
        c_snow = int(pkv["snow"])
        c_latest = pkv["latest"]
        check(c_valid and c_prom == exp_prom and c_snow == exp_snow and c_latest == exp_latest,
              f"C promote {name}: valid={c_valid} prom={c_prom} snow={c_snow} latest={c_latest}")
        # Reload promoted file in Python to confirm CRC & fields stay consistent
        cr = core.load_config_ini(dc)
        out_r = core.load_config_ini(dc)
        (dc / "config.ini").write_bytes(out_ini.read_bytes())
        out_r = core.load_config_ini(dc)
        check(out_r.snow == exp_snow and out_r.latest == exp_latest and out_r.crc32 == cr.crc32,
              f"roundtrip {name}: snow={out_r.snow} latest={out_r.latest} crc=0x{out_r.crc32:08X}")

    print("\n" + ("ALL PASS" if fails == 0 else "FAILURES") + f" (fails={fails})")
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
