import struct
import sys
from pathlib import Path

STOCK = Path(r"D:\DSH\SpeakerFastDolby\refs\Mi_acdb_cal.acdb.stock")
REF = Path(r"D:\DSH\SpeakerFastDolby\refs\Mi_acdb_cal.acdb.myron_ref")
OUT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(r"D:\DSH\SpeakerFastDolby\build\Mi_acdb_cal.acdb.patched")


def parse_acdb(buf: bytes):
    assert buf[:4] == b"ACDB", "bad magic"
    ver, body_sz = struct.unpack_from("<II", buf, 4)
    assert body_sz + 12 == len(buf), f"body_sz mismatch: {body_sz}+12 != {len(buf)}"
    pos = 12
    chunks = {}
    order = []
    while pos < len(buf):
        tag = buf[pos : pos + 4].decode("ascii")
        sz = struct.unpack_from("<I", buf, pos + 4)[0]
        assert pos + 8 + sz <= len(buf), f"truncated {tag}"
        chunks[tag] = buf[pos + 8 : pos + 8 + sz]
        order.append(tag)
        pos += 8 + sz
    assert pos == len(buf)
    return ver, order, chunks


def parse_sgit(d: bytes, check_sorted: bool = True):
    n = struct.unpack_from("<I", d, 0)[0]
    pos = 4
    out = {}
    sgids = []
    for _ in range(n):
        sgid, unk, sz = struct.unpack_from("<3I", d, pos)
        pos += 12
        pl = d[pos : pos + sz]
        pos += sz
        nmod = struct.unpack_from("<I", pl, 4)[0]
        mods = [struct.unpack_from("<2I", pl, 8 + i * 8) for i in range(nmod)]
        out[sgid] = mods
        sgids.append(sgid)
    assert pos == len(d), f"SGIT len mismatch {pos} != {len(d)}"
    if check_sorted:
        assert sgids == sorted(sgids), "SGIT not sorted"
    return out


def parse_cslu(d: bytes):
    n = struct.unpack_from("<I", d, 0)[0]
    pos = 4
    out = {}
    for _ in range(n):
        sgid, cnt = struct.unpack_from("<2I", d, pos)
        entries = [struct.unpack_from("<2I", d, pos + 8 + i * 8) for i in range(cnt)]
        out[sgid] = entries
        pos += 8 + cnt * 8
    assert pos == len(d), f"CSLU len mismatch {pos} != {len(d)}"
    return out


def parse_tmlu(d: bytes):
    n = struct.unpack_from("<I", d, 0)[0]
    assert 4 + n * 12 == len(d), "TMLU len mismatch"
    items = [struct.unpack_from("<3I", d, 4 + i * 12) for i in range(n)]
    keys = [(a, b) for a, b, _ in items]
    assert keys == sorted(keys), "TMLU not sorted"
    return {(a, b): c for a, b, c in items}


def parse_sclu(d: bytes):
    n = struct.unpack_from("<I", d, 0)[0]
    assert 4 + n * 16 == len(d), "SCLU len mismatch"
    items = [struct.unpack_from("<4I", d, 4 + i * 16) for i in range(n)]
    keys = [(a, b) for a, b, _, _ in items]
    assert keys == sorted(keys), "SCLU not sorted"
    return {(a, b): (u, o) for a, b, u, o in items}


def get_gkvl4(chunks):
    gkvt = chunks["GKVT"]
    sig = struct.pack("<4I", 0xA1000000, 0xA2000000, 0xAB000000, 0xAC000000)
    idx = gkvt.find(sig)
    assert idx != -1, "4-key GKVT missing"
    off = struct.unpack_from("<I", gkvt, idx + 16)[0]
    gkvl = chunks["GKVL"]
    nk, nrec = struct.unpack_from("<2I", gkvl, off)
    assert nk == 4
    rows = [struct.unpack_from("<6I", gkvl, off + 8 + i * 24) for i in range(nrec)]
    keys = [r[:4] for r in rows]
    assert keys == sorted(keys), "GKVL 4-key not sorted"
    return {r[:4]: (r[4], r[5]) for r in rows}


def get_gkvl3(chunks):
    gkvt = chunks["GKVT"]
    gkvl = chunks["GKVL"]
    sig = struct.pack("<3I", 0xA1000000, 0xA2000000, 0xAB000000)
    pos = 0
    while True:
        idx = gkvt.find(sig, pos)
        assert idx != -1, "3-key GKVT missing"
        off = struct.unpack_from("<I", gkvt, idx + 12)[0]
        if off + 8 <= len(gkvl) and struct.unpack_from("<I", gkvl, off)[0] == 3:
            nk, nrec = struct.unpack_from("<2I", gkvl, off)
            assert nk == 3
            rows = [struct.unpack_from("<5I", gkvl, off + 8 + i * 20) for i in range(nrec)]
            keys = [r[:3] for r in rows]
            assert keys == sorted(keys), "GKVL 3-key not sorted"
            return {r[:3]: (r[3], r[4]) for r in rows}
        pos = idx + 4


def get_scdo_conn(chunks, sclu, dst_sg, src_sg):
    assert (dst_sg, src_sg) in sclu, f"missing SCLU edge 0x{dst_sg:x}<-0x{src_sg:x}"
    _, scdo_off = sclu[(dst_sg, src_sg)]
    nconn, pool_off = struct.unpack_from("<2I", chunks["SCDO"], scdo_off)
    assert nconn == 1
    return struct.unpack_from("<4I", chunks["POOL"], pool_off + 8)


def get_graph_cal_subs(pool, cal_off):
    tot, nsub = struct.unpack_from("<2I", pool, cal_off)
    c = cal_off + 8
    out = {}
    for _ in range(nsub):
        sg, sz = struct.unpack_from("<2I", pool, c)
        out[sg] = pool[c + 8 : c + 8 + sz]
        c += 8 + sz
    assert c == cal_off + 4 + tot
    return out


def get_graph_topo(pool, graph_off):
    byte_len, nsub = struct.unpack_from("<2I", pool, graph_off)
    pos = graph_off + 8
    out = []
    for _ in range(nsub):
        sg, nsrc = struct.unpack_from("<2I", pool, pos)
        pos += 8
        srcs = list(struct.unpack_from(f"<{nsrc}I", pool, pos))
        pos += 4 * nsrc
        out.append((sg, srcs))
    assert pos == graph_off + 4 + byte_len
    return out


def get_cal_params(chunks, cslu, sgid):
    assert sgid in cslu, f"sgid 0x{sgid:x} missing from CSLU"
    cdlu_off = cslu[sgid][0][1]
    _, _, co, do, _ = struct.unpack_from("<5I", chunks["CDLU"], cdlu_off)
    n = struct.unpack_from("<I", chunks["CDDE"], co)[0]
    no = struct.unpack_from("<I", chunks["CDDO"], do)[0]
    assert n == no
    offs = struct.unpack_from(f"<{n}I", chunks["CDDO"], do + 4)
    out = []
    for i in range(n):
        iid, pid = struct.unpack_from("<2I", chunks["CDDE"], co + 4 + i * 8)
        o = offs[i]
        sz = struct.unpack_from("<I", chunks["POOL"], o)[0]
        out.append((pid, chunks["POOL"][o : o + 4 + sz]))
    return out


def main():
    sver, sorder, sc = parse_acdb(STOCK.read_bytes())
    rver, rorder, rc = parse_acdb(REF.read_bytes())
    over, oorder, oc = parse_acdb(OUT.read_bytes())
    assert sorder == oorder, "chunk order changed"
    assert sver == over

    osgit = parse_sgit(oc["SGIT"], check_sorted=True)
    rsgit = parse_sgit(rc["SGIT"], check_sorted=False)
    ocslu = parse_cslu(oc["CSLU"])
    rcslu = parse_cslu(rc["CSLU"])
    otmlu = parse_tmlu(oc["TMLU"])
    rtmlu = parse_tmlu(rc["TMLU"])
    osclu = parse_sclu(oc["SCLU"])

    sg4 = get_gkvl4(sc)
    rg4 = get_gkvl4(rc)
    og4 = get_gkvl4(oc)

    # 1. Verify ALL stock 4-key graphs are preserved byte-identically (graph + cal)!
    for k, (sg, sco) in sg4.items():
        assert k in og4, f"stock graph {k} dropped"
        og, oco = og4[k]
        assert get_graph_topo(sc["POOL"], sg) == get_graph_topo(oc["POOL"], og), f"topo changed for {k}"
        assert get_graph_cal_subs(sc["POOL"], sco) == get_graph_cal_subs(oc["POOL"], oco), f"cal changed for {k}"
    assert len(og4) == len(sg4) + 2, f"expected +2 graphs, got {len(og4) - len(sg4)}"
    print(f"[PASS] All {len(sg4)} stock 4-key graphs preserved verbatim; +2 MiDolbyFast graphs added.")

    # 2. Verify NO unwanted MiGameDAP (0x7f01/0x7f02) or HPCM edits!
    for inst in (0x7F01, 0x7F02):
        assert (0xA100000E, 0xA2000001, inst, 0xAC000100) not in og4, f"unexpected {hex(inst)}"
    for tag in oorder:
        if tag not in {"GKVT", "GKVL", "CSLU", "CDLU", "CDDE", "CDDO", "SCLU", "SCDO", "TMLU", "TMDE", "SGIT", "POOL"}:
            assert sc[tag] == oc[tag], f"unexpected change in {tag}"
    print("[PASS] Zero HPCM / MiGameDAP / unrelated chunk modifications.")

    # 3. Compare 0x7f11 and 0x7f12 structurally + parameter-by-parameter against myron_ref!
    for inst in (0x7F11, 0x7F12):
        key = (0xA100000E, 0xA2000001, inst, 0xAC000100)
        assert key in og4 and key in rg4
        og, oco = og4[key]
        rg, rco = rg4[key]
        otopo = get_graph_topo(oc["POOL"], og)
        rtopo = get_graph_topo(rc["POOL"], rg)
        assert len(otopo) == 5 and len(rtopo) == 5
        o_src, o_hub, o_mfc, o_dlb, o_dev = [x[0] for x in otopo]
        r_src, r_hub, r_mfc, r_dlb, r_dev = [x[0] for x in rtopo]
        assert (o_src, o_hub, o_dev) == (r_src, r_hub, r_dev)
        # Check chain edges in topo
        assert otopo[1][1] == [o_src] and otopo[2][1] == [o_hub] and otopo[3][1] == [o_mfc] and otopo[4][1] == [o_dlb]
        # Check SGIT modules
        assert [m for m, _ in osgit[o_mfc]] == [0x07001015]
        assert [m for m, _ in osgit[o_dlb]] == [0x100108DB]
        # Check TMLU tags
        assert (o_mfc, 0xC0000019) in otmlu
        assert (o_dlb, 0x0C00FA53) in otmlu
        # Check SCLU/SCDO connections
        for dst, src in [(o_dev, o_dlb), (o_dlb, o_mfc), (o_mfc, o_hub)]:
            assert (dst, src) in osclu, f"missing SCLU edge 0x{dst:x}<-0x{src:x}"
        # Check Dolby 95 params byte-for-byte vs myron_ref!
        op_dlb = get_cal_params(oc, ocslu, o_dlb)
        rp_dlb = get_cal_params(rc, rcslu, r_dlb)
        if op_dlb != rp_dlb:
            for i, ((rpid, rb), (opid, ob)) in enumerate(zip(rp_dlb, op_dlb)):
                if rpid != opid or rb != ob:
                    print(f"  DIFF[{i}]: rpid=0x{rpid:x} opid=0x{opid:x} rlen={len(rb)} olen={len(ob)}")
                    for j in range(0, min(len(rb), len(ob)), 4):
                        if rb[j:j+4] != ob[j:j+4]:
                            print(f"    +0x{j:02x}: ref={rb[j:j+4].hex()} out={ob[j:j+4].hex()}")
            raise AssertionError(f"Dolby params mismatch for 0x{inst:x}")
        # Check MFC 3 params byte-for-byte vs myron_ref!
        op_mfc = get_cal_params(oc, ocslu, o_mfc)
        rp_mfc = get_cal_params(rc, rcslu, r_mfc)
        assert op_mfc == rp_mfc, f"MFC params mismatch for 0x{inst:x}"
        # Check reused subgraph cal blocks verbatim
        osubs = get_graph_cal_subs(oc["POOL"], oco)
        rsubs = get_graph_cal_subs(rc["POOL"], rco)
        for sg in (o_src, o_hub, o_dev):
            assert osubs[sg] == rsubs[sg], f"reused cal mismatch for 0x{sg:x}"
        print(f"[PASS] LL inst=0x{inst:04x}: 5-subgraph chain, SGIT, TMLU, SCLU/SCDO, 95 Dolby params, and 3 MFC params 100% match myron_ref!")

    # 4. Verify ALL stock 3-key graphs preserved verbatim + ULL 0xA1000011 0x7f11/0x7f12!
    ssclu = parse_sclu(sc["SCLU"])
    sg3 = get_gkvl3(sc)
    og3 = get_gkvl3(oc)
    for k, (sg, sco) in sg3.items():
        assert k in og3, f"stock 3-key graph {k} dropped"
        og, oco = og3[k]
        assert get_graph_topo(sc["POOL"], sg) == get_graph_topo(oc["POOL"], og), f"3-key topo changed for {k}"
        assert get_graph_cal_subs(sc["POOL"], sco) == get_graph_cal_subs(oc["POOL"], oco), f"3-key cal changed for {k}"
    assert len(og3) == len(sg3) + 2, f"expected +2 3-key ULL graphs, got {len(og3) - len(sg3)}"
    print(f"[PASS] All {len(sg3)} stock 3-key graphs preserved verbatim; +2 ULL MiDolbyFast graphs added.")

    ref_ll_key = (0xA100000E, 0xA2000001, 0x7F11, 0xAC000100)
    r_ll_g, _ = rg4[ref_ll_key]
    _, _, r_ll_mfc, r_ll_dlb, _ = [x[0] for x in get_graph_topo(rc["POOL"], r_ll_g)]
    rp_dlb_ref = get_cal_params(rc, rcslu, r_ll_dlb)
    rp_mfc_ref = get_cal_params(rc, rcslu, r_ll_mfc)

    expected_ports = {0x7F11: 0x0E, 0x7F12: 0x16}
    for inst in (0x7F11, 0x7F12):
        skey = (0xA1000011, 0xA2000001, inst - 0x7F10)
        key = (0xA1000011, 0xA2000001, inst)
        assert key in og3, f"missing ULL graph {key}"
        sg, sco = sg3[skey]
        stopo = get_graph_topo(sc["POOL"], sg)
        s_src, s_pp, s_dev = [x[0] for x in stopo]
        og, oco = og3[key]
        otopo = get_graph_topo(oc["POOL"], og)
        assert len(otopo) == 4, f"expected 4-subgraph ULL chain, got {len(otopo)}"
        o_src, o_mfc, o_dlb, o_dev = [x[0] for x in otopo]
        assert (o_src, o_dev) == (s_src, s_dev)
        assert otopo[1][1] == [o_src] and otopo[2][1] == [o_mfc] and otopo[3][1] == [o_dlb]
        assert [m for m, _ in osgit[o_mfc]] == [0x07001015]
        assert [m for m, _ in osgit[o_dlb]] == [0x100108DB]
        assert (o_mfc, 0xC0000019) in otmlu
        assert (o_dlb, 0x0C00FA53) in otmlu
        if inst == 0x7F11:
            assert (o_mfc, 0xC0000039) in otmlu, "missing TAG_MFC_ALT 0xC0000039 for ULL inst=0x7f11"
        # Check exact speaker mixer port preservation (0x4012:0x0e / 0x16)
        _, _, _, _, = get_scdo_conn(sc, ssclu, s_pp, s_src)
        _, _, spk_iid, spk_port = get_scdo_conn(oc, osclu, o_mfc, o_src)
        assert spk_iid == 0x4012 and spk_port == expected_ports[inst], \
            f"unexpected speaker mixer port for 0x{inst:x}: 0x{spk_iid:x}:0x{spk_port:x}"
        get_scdo_conn(oc, osclu, o_dev, o_dlb)
        get_scdo_conn(oc, osclu, o_dlb, o_mfc)
        # Check Dolby 95 params and MFC 3 params match myron_ref
        assert get_cal_params(oc, ocslu, o_dlb) == rp_dlb_ref, f"ULL Dolby params mismatch for 0x{inst:x}"
        assert get_cal_params(oc, ocslu, o_mfc) == rp_mfc_ref, f"ULL MFC params mismatch for 0x{inst:x}"
        # Check reused stock subgraphs verbatim
        ssubs = get_graph_cal_subs(sc["POOL"], sco)
        osubs = get_graph_cal_subs(oc["POOL"], oco)
        assert osubs[o_src] == ssubs[s_src] and osubs[o_dev] == ssubs[s_dev]
        print(f"[PASS] ULL inst=0x{inst:04x}: 4-subgraph chain, mixer 0x{spk_iid:x}:0x{spk_port:02x}, SGIT, TMLU, SCLU/SCDO, 95 Dolby params, and 3 MFC params verified!")

    print(f"\nALL CHECKS PASSED! Output size: {len(OUT.read_bytes())} bytes (delta {len(OUT.read_bytes()) - len(STOCK.read_bytes()):+d} bytes)")


if __name__ == "__main__":
    main()
