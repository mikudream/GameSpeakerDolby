"""Synthetic speaker-channel tests for acdb_fast_patcher capability detection.

Mutates the stock myron post-Dolby MFC (0x41c3 in SG 0xb000019f) to N-channel
in/out with a given bit depth, runs the patcher, and verifies that:
  * inspect reports speaker_channels=N / post_mfc_in_ch=N / bits
  * Dolby PID 0x000108DE in the new FAST graphs stays byte-identical to stock
    (2->4 matrix NOT applied for N != 4)
  * new LL/ULL MFC 0x08001024 carries N channels / requested bit depth

Usage: python synthetic_channels.py <patcher_exe> <stock.acdb> <work_dir>
"""
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from verify_acdb import (parse_acdb, parse_cslu, get_cal_params, get_gkvl4,  # noqa: E402
                         get_gkvl3, get_graph_topo)

DOLBY_SG = 0xB000019F
MFC_IID = 0x41C3
DOLBY_IID = 0x41D2


def serialize(ver, order, chunks):
    body = b"".join(t.encode() + struct.pack("<I", len(chunks[t])) + chunks[t] for t in order)
    return b"ACDB" + struct.pack("<II", ver, len(body)) + body


def mutate(stock: bytes, nch: int, bits: int) -> bytes:
    ver, order, c = parse_acdb(stock)
    pool = bytearray(c["POOL"])
    cslu = parse_cslu(c["CSLU"])
    cdlu_off = cslu[DOLBY_SG][0][1]
    _, _, co, do, _ = struct.unpack_from("<5I", c["CDLU"], cdlu_off)
    n = struct.unpack_from("<I", c["CDDE"], co)[0]
    offs = struct.unpack_from(f"<{n}I", c["CDDO"], do + 4)
    hit = set()
    for i in range(n):
        iid, pid = struct.unpack_from("<2I", c["CDDE"], co + 4 + i * 8)
        if iid != MFC_IID:
            continue
        o = offs[i]
        if pid == 0x0800101F:
            struct.pack_into("<HH", pool, o + 8, nch, nch)
            hit.add(pid)
        elif pid == 0x08001024:
            struct.pack_into("<HH", pool, o + 8, bits, nch)
            hit.add(pid)
    assert hit == {0x0800101F, 0x08001024}, f"mutation targets not found: {hit}"
    c["POOL"] = bytes(pool)
    return serialize(ver, order, c)


def run(exe, *args):
    p = subprocess.run([exe, *args], capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr


def stock_param(chunks, pid):
    cslu = parse_cslu(chunks["CSLU"])
    # get_cal_params ignores iid; read with an explicit Dolby iid filter
    cdlu_off = cslu[DOLBY_SG][0][1]
    _, _, co, do, _ = struct.unpack_from("<5I", chunks["CDLU"], cdlu_off)
    n = struct.unpack_from("<I", chunks["CDDE"], co)[0]
    offs = struct.unpack_from(f"<{n}I", chunks["CDDO"], do + 4)
    for i in range(n):
        iid, p = struct.unpack_from("<2I", chunks["CDDE"], co + 4 + i * 8)
        if iid == DOLBY_IID and p == pid:
            sz = struct.unpack_from("<I", chunks["POOL"], offs[i])[0]
            return chunks["POOL"][offs[i]: offs[i] + 4 + sz]
    raise AssertionError("stock param not found")


def check_case(exe, stock_path: Path, work: Path, nch: int, bits: int):
    src = work / f"syn_{nch}ch.acdb"
    out = work / f"syn_{nch}ch.patched.acdb"
    src.write_bytes(mutate(stock_path.read_bytes(), nch, bits))

    rc, so, se = run(exe, "inspect", str(src))
    kv = dict(l.split("=", 1) for l in so.strip().splitlines() if "=" in l)
    assert rc == 0, f"inspect rc={rc}: {so}{se}"
    assert kv["speaker_channels"] == str(nch), kv
    assert kv["post_mfc_in_ch"] == str(nch), kv
    assert kv["speaker_bits"] == str(bits), kv
    assert kv["matrix_2to4"] == ("1" if nch == 4 else "0"), kv

    rc, so, se = run(exe, "patch", str(src), str(out))
    assert rc == 0, f"patch rc={rc}: {so}{se}"
    rc, so, _ = run(exe, "check", str(out))
    assert rc == 0 and so.strip() == "patched", so

    _, _, sc = parse_acdb(src.read_bytes())
    _, _, oc = parse_acdb(out.read_bytes())
    ocslu = parse_cslu(oc["CSLU"])
    stock_chmix = stock_param(sc, 0x000108DE)

    graphs = []
    g4 = get_gkvl4(oc)
    for inst in (0x7F11, 0x7F12):
        go, _ = g4[(0xA100000E, 0xA2000001, inst, 0xAC000100)]
        t = [x[0] for x in get_graph_topo(oc["POOL"], go)]
        graphs.append(("LL", inst, t[2], t[3]))
    g3 = get_gkvl3(oc)
    for inst in (0x7F11, 0x7F12):
        go, _ = g3[(0xA1000011, 0xA2000001, inst)]
        t = [x[0] for x in get_graph_topo(oc["POOL"], go)]
        graphs.append(("ULL", inst, t[1], t[2]))

    for kind, inst, mfc_sg, dlb_sg in graphs:
        dparams = dict(get_cal_params(oc, ocslu, dlb_sg))
        mparams = dict(get_cal_params(oc, ocslu, mfc_sg))
        chmix = dparams[0x000108DE]
        if nch == 4:
            assert chmix != stock_chmix, f"{kind} 0x{inst:x}: matrix expected for 4ch"
        else:
            assert chmix == stock_chmix, f"{kind} 0x{inst:x}: Dolby 0x108DE modified for {nch}ch!"
        assert dparams[0x08001026][4:8] == b"\0\0\0\0", "Dolby enable should default 0"
        fmt = mparams[0x08001024]
        assert len(fmt) % 4 == 0, "MFC out fmt not 4-byte aligned"
        sr, b, ch = struct.unpack_from("<IHH", fmt, 4)
        assert (sr, b, ch) == (48000, bits, nch), f"{kind} 0x{inst:x}: fmt {sr}/{b}/{ch}"
        cfg = mparams[0x0800101F]
        oc_, ic_ = struct.unpack_from("<HH", cfg, 8)
        assert (oc_, ic_) == (nch, nch), f"{kind} cfg {oc_}/{ic_}"
    print(f"[PASS] synthetic {nch}ch/{bits}bit: inspect, patch, check, Dolby 0x108DE "
          f"{'4ch matrix' if nch == 4 else 'stock (no 2->4 matrix)'}, LL+ULL MFC {nch}ch/{bits}bit")
    src.unlink()
    out.unlink()


def main():
    exe, stock, work = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
    work.mkdir(parents=True, exist_ok=True)
    for nch, bits in ((2, 24), (1, 16), (4, 32)):
        check_case(exe, stock, work, nch, bits)
    print("ALL SYNTHETIC CHANNEL CHECKS PASSED")


if __name__ == "__main__":
    main()
