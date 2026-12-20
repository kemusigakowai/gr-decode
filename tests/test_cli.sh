#!/usr/bin/env bash
set -euo pipefail

GR_CLI="$1"
SRC_DIR="${2:-}"

TMPDIR="$(mktemp -d "${TMPDIR:-/tmp}/gr_decode_cli_test.XXXXXX")"
trap 'rm -rf "$TMPDIR"' EXIT

export XDG_CONFIG_HOME="$TMPDIR/xdg"
unset GR_CALIB || true

expect_rc() {
    local want="$1"
    shift
    local got=0
    "$@" >"$TMPDIR/stdout" 2>"$TMPDIR/stderr" || got=$?
    if [[ "$got" -ne "$want" ]]; then
        echo "FAIL: expected rc=$want, got rc=$got for: $*" >&2
        echo "--- stdout ---" >&2; cat "$TMPDIR/stdout" >&2
        echo "--- stderr ---" >&2; cat "$TMPDIR/stderr" >&2
        exit 1
    fi
}

# 1. Version & top-level help
VER_OUT="$("$GR_CLI" --version)"
echo "CLI version: $VER_OUT"
HAS_ROOT=0
if [[ "$VER_OUT" == *"ROOT=ON"* ]]; then HAS_ROOT=1; fi
HAS_ONLINE=0
if [[ "$VER_OUT" == *"ONLINE=ON"* ]]; then HAS_ONLINE=1; fi

expect_rc 0 "$GR_CLI" --help
expect_rc 2 "$GR_CLI"
expect_rc 2 "$GR_CLI" unknown-cmd
for cmd in inspect convert xt eval online config; do
    expect_rc 0 "$GR_CLI" "$cmd" --help
done

# 2. Generate self-contained synthetic calib dir + synthetic META/SLICE .dat (via python3)
python3 - "$TMPDIR" <<'PY'
import math, os, struct, sys

tmp = sys.argv[1]
cdir = os.path.join(tmp, "calib")
os.makedirs(cdir, exist_ok=True)

with open(os.path.join(cdir, "gr.map"), "w") as f:
    f.write(
        "vdc.x1 0-191 0x02a0 0-191\n"
        "vdc.u1 0-207 0x02a1 0-207\n"
        "vdc.x2 0-191 0x02a2 0-191\n"
        "vdc.u2 0-207 0x02a3 0-207\n"
        "pla_str.ps1 L-R 0x02a9 0-1\n"
        "pla_str.ps2 L-R 0x02a9 2-3\n"
        "pla_str.ps3 L-R 0x02a9 4-5\n"
        "pla_att.ps1 L-R 0x02a8 0-1\n"
        "pla_att.ps2 L-R 0x02a8 2-3\n"
        "pla_att.ps3 L-R 0x02a8 4-5\n"
        "rf 0 0x02a9 10\n"
    )
with open(os.path.join(cdir, "vdc_tcal.dat"), "w") as f:
    for _ in range(800): f.write("0.0 1.0\n")
with open(os.path.join(cdir, "pla_str_tcal.dat"), "w") as f:
    for _ in range(6): f.write("0.0 0.0009765625\n")
with open(os.path.join(cdir, "pla_att_tcal.dat"), "w") as f:
    for _ in range(6): f.write("0.0 1.0\n")
with open(os.path.join(cdir, "rf_tcal.dat"), "w") as f:
    f.write("0.0 0.0009765625\n")
for p in ("x1.dat", "u1.dat", "x2.dat", "u2.dat"):
    with open(os.path.join(cdir, p), "w") as f:
        f.write("2\n-250.0 0.0\n50.0 1.0\n")
with open(os.path.join(cdir, "geometry.yaml"), "w") as f:
    f.write("position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n")
with open(os.path.join(cdir, "plane.yaml"), "w") as f:
    f.write(
        "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
        "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
        "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
        "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
    )
with open(os.path.join(cdir, "calib.conf"), "w") as f:
    f.write(
        "[detector]\n"
        "vdc_id_offsets = 0, 192, 400, 592\n"
        "runs = *\n"
        "pl_ref = ps2\n"
        "bld_vdc_offset_ns = 0.0\n"
        "[analysis]\n"
        "save_detail = summary\n"
        "thx_gate_deg = -10.0:10.0\n"
        "y_gate_mm = -40.0:40.0\n"
        "central_momentum_mev_c = 1000.0\n"
        "particle_mass_mev = 938.272\n"
        "focal_dispersion_mm_per_pct = 218.51\n"
        "[hist]\n"
        "enabled = true\n"
    )

def magic64(s):
    b = s.encode("ascii").ljust(8, b"\x00")
    return struct.unpack("<Q", b)[0]

def rec(magic, flags, extra, payload):
    hlen = 16 + len(extra)
    tlen = hlen + len(payload)
    return struct.pack("<QIHH", magic64(magic), tlen, hlen, flags) + extra + payload

def pack_w(tag, ftype, ch, tdc, tot):
    w = (tag & 0x3f) << 58
    if ftype == 5:
        w |= ((ch & 0x7f) << 51) | ((tot & 0x3fffff) << 29) | (tdc & 0x1fffffff)
    else:
        w |= ((ch & 0xff) << 50) | ((tot & 0xffff) << 34) | ((tdc & 0x7ffff) << 15)
    return w

def hbf(words):
    return rec("HRTBEAT", 0, b"", b"".join(struct.pack("<Q", w) for w in words))

def stf(tf, ftype, fid, words):
    ex = struct.pack("<III", tf, ftype, fid) + b"\x00" * 20
    return rec("SUBTIME", 0, ex, hbf(words))

planes = [
    (-180.0, 192, 6.0, 0.0, 95.5),
    (-140.0, 208, 6.0, 48.2, 103.5),
    (140.0, 192, 6.0, 0.0, 95.5),
    (180.0, 208, 6.0, 48.2, 103.5),
]

buf = bytearray()
fsnk_ex = bytearray(288)
struct.pack_into("<Q", fsnk_ex, 8, 9900)
buf += rec("FILESNK", 0, bytes(fsnk_ex), b"")

import random
rng = random.Random(12345)
for i in range(360):
    tf = 100 + i
    hb = 200 + i
    d1 = (0x1c << 58) | hb
    d2 = (0x1e << 58)
    t_ref = 2000.0
    x_fp = rng.gauss(10.0, 1.2)
    y_fp = rng.uniform(-5.0, 5.0)
    a = math.tan(math.radians(rng.uniform(-3.0, 3.0)))
    b = math.tan(math.radians(rng.uniform(-1.5, 1.5)))
    s45 = math.sin(math.radians(45.0))
    c45 = math.cos(math.radians(45.0))
    ax = (a * c45 - s45) / (c45 + a * s45)
    by = b * (c45 - ax * s45)

    trg_pay = struct.pack("<II", 500, 0xaa000000)
    flt_ex = struct.pack("<II", tf, 1) + b"\x00" * 32
    mc = bytearray(rec("FLTLOGI", 0, flt_ex, rec("TRGTIME", 0, b"", trg_pay)))
    for f in range(10):
        mc += stf(tf, 5 if f == 9 else 6, 0xc0a802a0 + f, [d1, d2])
    buf += rec("TIMEFRM", 1, struct.pack("<II", tf, 10), bytes(mc))

    sc = bytearray()
    for p, (z, nwire, pitch, ang, cw) in enumerate(planes):
        rad = math.radians(ang)
        pos_mm = math.cos(rad) * (x_fp + ax * z) + math.sin(rad) * (y_fp + by * z)
        pw = pos_mm / pitch + cw
        w0 = int(math.floor(pw)) - 1
        ws = []
        for k in range(4):
            w = w0 + k
            d = min(10.0, abs((w - pw) * 3.5))
            dt = -250.0 + (d / 10.0) * 300.0
            ws.append(pack_w(0x0b, 6, w, int(round(t_ref + dt)), 30))
        ws += [d1, d2]
        sc += stf(tf, 6, 0xc0a802a0 + p, ws)
    for f in range(4, 8):
        sc += stf(tf, 6, 0xc0a802a0 + f, [d1, d2])
    att_ws = [pack_w(0x0b, 6, ch, int(t_ref), 36) for ch in range(6)] + [d1, d2]
    sc += stf(tf, 6, 0xc0a802a8, att_ws)
    hr_ws = [pack_w(0x0b, 5, ch, int(t_ref * 1024), 36 * 1024) for ch in range(6)]
    hr_ws += [pack_w(0x0b, 5, 10, int((t_ref + 10.0) * 1024), 10 * 1024), d1, d2]
    sc += stf(tf, 5, 0xc0a802a9, hr_ws)
    buf += rec("TIMEFRM", 2, struct.pack("<II", tf, 10), bytes(sc))

buf += rec("FILETRL", 0, bytes(fsnk_ex), b"")
with open(os.path.join(tmp, "run9900.dat"), "wb") as f:
    f.write(buf)
PY

CALIB="$TMPDIR/calib"
DAT="$TMPDIR/run9900.dat"
GRD="$TMPDIR/run9900.grd"
BLD="$TMPDIR/run9900.bld"
ROOT_OUT="$TMPDIR/run9900.root"

# 3. `config` subcommand (set-calib / show / unset-calib)
expect_rc 0 "$GR_CLI" config set-calib "$CALIB"
CFG_OUT="$("$GR_CLI" config)"
[[ "$CFG_OUT" == *"$CALIB"* ]] || { echo "FAIL: config did not store calib path" >&2; exit 1; }
expect_rc 0 "$GR_CLI" config unset-calib

# 4. `convert` .dat -> .grd (with --jobs 4), silent on normal success
OUT_CVT="$("$GR_CLI" convert "$DAT" "$GRD" --jobs 4)"
[[ -z "$OUT_CVT" ]] || { echo "FAIL: convert should be silent on stdout" >&2; exit 1; }

# Overwrite refusal (exit 1) and -f override (exit 0)
expect_rc 1 "$GR_CLI" convert "$DAT" "$GRD"
expect_rc 0 "$GR_CLI" convert "$DAT" "$GRD" -f --jobs 4

# 5. `convert` .dat -> .bld and .grd -> .bld (output-only BLD1)
expect_rc 0 "$GR_CLI" convert "$DAT" "$BLD" --calib "$CALIB"
BLD2="$TMPDIR/from_grd.bld"
expect_rc 0 "$GR_CLI" convert "$GRD" "$BLD2" --calib "$CALIB"

# Reject `.bld` as input (exit code 2!)
expect_rc 2 "$GR_CLI" inspect "$BLD"
expect_rc 2 "$GR_CLI" convert "$BLD" "$TMPDIR/x.grd"
if [[ "$HAS_ROOT" -eq 1 ]]; then
    expect_rc 2 "$GR_CLI" eval "$BLD" --calib "$CALIB"
fi

# Reject retired `.aroot` / `.wroot` and `--wsana-fit` (exit code 2!)
expect_rc 2 "$GR_CLI" convert "$GRD" "$TMPDIR/bad.aroot" --calib "$CALIB"
expect_rc 2 "$GR_CLI" convert "$GRD" "$TMPDIR/bad.wroot" --calib "$CALIB"
expect_rc 2 "$GR_CLI" convert "$GRD" "$TMPDIR/bad.root" --calib "$CALIB" --wsana-fit legacy
expect_rc 2 "$GR_CLI" eval "$GRD" --calib "$CALIB" --a -0.1:0.1

# 6. `inspect` on .dat and .grd (single & multi-file)
expect_rc 0 "$GR_CLI" inspect "$DAT"
expect_rc 0 "$GR_CLI" inspect "$GRD" --full-scan --jobs 4
expect_rc 0 "$GR_CLI" inspect "$DAT" "$GRD"

# HBF slice extraction
expect_rc 0 "$GR_CLI" convert "$GRD" "$TMPDIR/hbf205.grd" --hbf 205
expect_rc 0 "$GR_CLI" inspect "$TMPDIR/hbf205.grd"

# Truncated .grd inspect returns exit code 3
TRUNC="$TMPDIR/trunc.grd"
cp "$GRD" "$TRUNC"
python3 - "$TRUNC" <<'PY'
import os, sys
p = sys.argv[1]
with open(p, "r+b") as f:
    f.seek(0, os.SEEK_END)
    f.truncate(max(0, f.tell() - 16))
PY
expect_rc 3 "$GR_CLI" inspect "$TRUNC"

# 7. `xt` command
expect_rc 0 "$GR_CLI" xt "$GRD" "$TMPDIR/xt_out" --calib "$CALIB" --method smoothed --jobs 4
test -f "$TMPDIR/xt_out/x1.dat"
test -f "$TMPDIR/xt_out/u2.dat"

# C1: `xt --force` with <out_dir> == calib dir must fail with exit 2 and keep original x1.dat unchanged
X1_HASH_BEFORE="$(sha256sum "$CALIB/x1.dat" | awk '{print $1}')"
expect_rc 2 "$GR_CLI" xt --force "$GRD" "$CALIB" --calib "$CALIB"
X1_HASH_AFTER="$(sha256sum "$CALIB/x1.dat" | awk '{print $1}')"
[[ "$X1_HASH_BEFORE" == "$X1_HASH_AFTER" ]] || { echo "FAIL: C1 modified calib/x1.dat" >&2; exit 1; }

# C1: `xt --force` with calib.conf pointing to drift tables in another dir must fail with exit 2
SPLIT_CONF_DIR="$TMPDIR/split_conf"
mkdir -p "$SPLIT_CONF_DIR"
cat > "$SPLIT_CONF_DIR/calib.conf" <<EOF
[detector]
vdc_id_offsets = 0, 192, 400, 592
runs = *
calib_dir = $CALIB
xt_dir = $CALIB
pl_ref = ps2
[analysis]
save_detail = summary
EOF
expect_rc 2 "$GR_CLI" xt --force "$GRD" "$CALIB" --calib "$SPLIT_CONF_DIR/calib.conf"
X1_HASH_SPLIT="$(sha256sum "$CALIB/x1.dat" | awk '{print $1}')"
[[ "$X1_HASH_BEFORE" == "$X1_HASH_SPLIT" ]] || { echo "FAIL: C1 split-conf modified calib/x1.dat" >&2; exit 1; }

# C1: `xt --force` where an input file is `<out_dir>/x1.dat` must fail with exit 2
XT_ALIAS_DIR="$TMPDIR/xt_alias"
mkdir -p "$XT_ALIAS_DIR"
cp "$GRD" "$XT_ALIAS_DIR/x1.dat"
ALIAS_HASH_BEFORE="$(sha256sum "$XT_ALIAS_DIR/x1.dat" | awk '{print $1}')"
expect_rc 2 "$GR_CLI" xt --force "$XT_ALIAS_DIR/x1.dat" "$XT_ALIAS_DIR" --calib "$CALIB"
ALIAS_HASH_AFTER="$(sha256sum "$XT_ALIAS_DIR/x1.dat" | awk '{print $1}')"
[[ "$ALIAS_HASH_BEFORE" == "$ALIAS_HASH_AFTER" ]] || { echo "FAIL: C1 input alias modified x1.dat" >&2; exit 1; }

# M7: missing option value followed by another option must fail with exit 2
expect_rc 2 "$GR_CLI" convert "$DAT" --calib --force "$TMPDIR/m7.grd"
expect_rc 2 "$GR_CLI" eval "$GRD" --log --holdout

# L1: duplicate --jobs must fail with exit 2
expect_rc 2 "$GR_CLI" inspect "$GRD" --jobs 1 --jobs 2
expect_rc 2 "$GR_CLI" convert "$DAT" "$TMPDIR/dup_jobs.grd" --jobs 1 --jobs 2

# 8. ROOT-dependent commands (`convert -> .root`, `--all-tracks`, `--full`, `--salvage`, `eval`)
if [[ "$HAS_ROOT" -eq 1 ]]; then
    expect_rc 0 "$GR_CLI" convert "$GRD" "$ROOT_OUT" --calib "$CALIB"
    expect_rc 0 "$GR_CLI" convert "$GRD" "$TMPDIR/tracks.root" --calib "$CALIB" --all-tracks
    expect_rc 0 "$GR_CLI" convert "$GRD" "$TMPDIR/full.root" --calib "$CALIB" --full
    expect_rc 0 "$GR_CLI" inspect "$ROOT_OUT"
    expect_rc 3 "$GR_CLI" convert "$TRUNC" "$TMPDIR/salvaged.root" --calib "$CALIB" --salvage
    expect_rc 0 "$GR_CLI" eval "$ROOT_OUT" --thx -10:10 --x -10:30 --log "$TMPDIR/eval.tsv"
    expect_rc 0 "$GR_CLI" eval "$GRD" --calib "$CALIB" --thx -10:10 --x -10:30
    expect_rc 0 "$GR_CLI" eval "$DAT" --calib "$CALIB" --thx -10:10 --x -10:30
    test -f "$TMPDIR/eval.tsv"
else
    expect_rc 1 "$GR_CLI" convert "$GRD" "$ROOT_OUT" --calib "$CALIB"
    expect_rc 1 "$GR_CLI" eval "$GRD" --calib "$CALIB"
fi

# 9. `online` usage check (reject conflicting flags with exit code 2)
expect_rc 2 "$GR_CLI" online --replay "$TMPDIR/test.dat"
expect_rc 2 "$GR_CLI" online --replay "" --output "$TMPDIR/test.root"
expect_rc 2 "$GR_CLI" online --replay sample.dat --output h.root --endpoint tcp://127.0.0.1:5555
expect_rc 2 "$GR_CLI" online --artemis --no-calib
expect_rc 2 "$GR_CLI" online --artemis --port 0
expect_rc 2 "$GR_CLI" online --artemis --save capture.grraw
expect_rc 2 "$GR_CLI" online --endpoint tcp://localhost:1111 tcp://localhost:2222
expect_rc 2 "$GR_CLI" online tcp://127.0.0.1:5555 --calib "$CALIB" --no-calib
expect_rc 2 "$GR_CLI" online tcp://127.0.0.1:5555 --pubsub
if [[ "$HAS_ONLINE" -eq 0 ]]; then
    expect_rc 1 "$GR_CLI" online tcp://127.0.0.1:5555 --no-calib
fi

echo "test_cli.sh OK"
