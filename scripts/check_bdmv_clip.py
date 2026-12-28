#!/usr/bin/env python3
# Apache License 2.0, see LICENSE and NOTICE.
"""Exercise PID planning, protected clip writes, IG PES and independent read-back."""

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from check_bluray_demux import generate


def require(test, label):
    if not test:
        raise AssertionError(label)


def pid_at(data, pos):
    return struct.unpack_from(">H", data, pos + 5)[0] & 8191


def packets(data, pid):
    return (i for i in range(0, len(data), 192) if pid_at(data, i) == pid)


def pts(value, prefix):
    return bytes([prefix * 16 + ((value >> 29) & 14) + 1, (value >> 22) & 255,
                  ((value >> 14) & 254) + 1, (value >> 7) & 255, ((value << 1) & 254) + 1])


def ig_pes(payload, tick):
    return (b"\0\0\1\xbd" + struct.pack(">H", 13 + len(payload)) + b"\x84\xc0\x0a" +
            pts(tick, 3) + pts(tick - 900, 1) + payload)


def check(root, exe):
    def invoke(*args, error=None):
        cmd = subprocess.run([exe, *args], cwd=root, timeout=90, encoding="utf-8", errors="replace",
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if error is None and cmd.returncode or error is not None and (not cmd.returncode or error not in cmd.stdout):
            raise RuntimeError(f"{args} expected {error}\n{cmd.stdout}")
        return cmd.stdout

    def job(options, tracks, dest, error=None):
        meta = root / "job.meta"
        meta.write_text("MUXOPT " + options + "\n" + tracks + "\n", encoding="utf-8")
        return invoke(meta, dest, error=error)

    def inspect(path, *options, error=None, deep=True):
        return json.loads(invoke("--check-bdmv-clip" + ("=deep" if deep else ""), *options, path, error=error))

    generate(root)
    video = 'V_MPEG4/ISO/AVC, "v.264", fps=24'
    audio = 'A_AC3, "core.ac3", lang=eng'
    other = 'A_AC3, "second.ac3", lang=fra'
    job("--blu-ray --start-time=00:00:30.000", f"{video}\n{audio}\n{other}", "original")
    disc = root / "original/BDMV"
    src = disc / "STREAM/00000.m2ts"
    clpi = disc / "CLIPINF/00000.clpi"
    original, info = src.read_bytes(), clpi.read_bytes()
    source = inspect(src)
    require(source["entryPoints"] > 1 and source["status"] == "success", "source clip")
    rawvideo = f'V_MPEG4/ISO/AVC, "{src}", track=4113'
    rawsecond = f'A_AC3, "{src}", track=4353'

    job("--keep-source-pids", f"{rawvideo}\n{rawsecond}", "preserved.m2ts")
    out = (root / "preserved.m2ts").read_bytes()
    require(any(packets(out, 4353)) and not any(packets(out, 4352)), "preserved audio PID")
    job("", f"{video}, output-pid=0x321\n{audio}\n{other}, output-pid=4352", "explicit.m2ts")
    out = (root / "explicit.m2ts").read_bytes()
    require(all(any(packets(out, pid)) for pid in (0x321, 4352, 4353)), "reserve before automatic assignment")
    job("--blu-ray", f"{video}\n{audio}, output-pid=4357", "assigned")
    require(4357 in {t["pid"] for t in inspect(root / "assigned/BDMV/STREAM/00000.m2ts")["tracks"]},
            "normal Blu-ray PMT and CLPI")
    for pid in ["0", "0x1f", "256", "4097", "8191", "8192", "45bad"]:
        job("", f"{video}\n{audio}, output-pid={pid}", "bad.ts", "reserved output PID")
    job("", f"{audio}, output-pid=4357\n{other}, output-pid=4357", "bad.ts", "Duplicate output PID")
    job("--blu-ray", f"{video}\n{audio}, output-pid=4608", "bad", "PID group")
    print("13  Reserved, explicit, retained and automatically assigned PIDs")

    opts = "--bdmv-clip --keep-source-pids --preserve-es"
    all_tracks = opts + f' --source-clip="{src}"'
    job(all_tracks, "", "clone")
    clone = root / "clone/00000.m2ts"
    require(clone.read_bytes() == original and clone.with_suffix(".clpi").read_bytes() == info, "identity")
    scan = subprocess.run([exe, "--json", "--scan", "job.meta", "dry-clip"], cwd=root,
                          timeout=90, capture_output=True)
    require(scan.returncode == 7 and not (root / "dry-clip").exists(), "dry clip must warn without writing")
    sizes = {Path(f["name"]).name: f["bytes"] for f in json.loads(scan.stdout)["scan"]["files"]}
    require(sizes == {src.name: len(original), clpi.name: len(info)}, "dry clip counts media without read-back")
    job(all_tracks, "", src.parent, "overwrite")
    job(all_tracks, "", root / "named/00000.m2ts")
    require((root / "named/00000.clpi").read_bytes() == info, "explicit clip path")
    job(all_tracks, "", root / "00001.m2ts", "clip number")
    job(opts, rawvideo + ", fps=25", "bad", "Cannot preserve")
    job(opts, f"{rawvideo}\n{rawsecond}, output-pid=4609", "bad", "PID mapping")
    job(opts, f"{rawvideo}\n{rawsecond}, output-pid=4357, lang=zho", "remap")
    remap = root / "remap/00000.m2ts"
    mapped = inspect(remap)
    require({t["pid"] for t in mapped["tracks"]} == {4113, 4357}, "drop and reassign")
    require(b"zho" in remap.with_suffix(".clpi").read_bytes(), "CLPI language")
    require((mapped["startPts"], mapped["endPts"]) == (source["startPts"], source["endPts"]), "clip clock")
    print("14  Numbered clip pair, CLPI coding information, removal and remapping")

    # Synthetic interactive graphics PES with distinct DTS and PTS. Test the
    # opaque byte transport, without depending on a particular menu author.
    ig = ig_pes(b"\x18\x01\x00" + bytes(range(256)), 2700000) + ig_pes(b"\x80\0\0", 3600000)
    (root / "menu.ig.pes").write_bytes(ig)
    job(all_tracks, 'S_HDMV/IGS, "menu.ig.pes", lang=eng, output-pid=0x1401', "menu")
    menu = root / "menu/00000.m2ts"
    job(opts + " --export-ig", f'auto, "{menu}", track=4113\nS_HDMV/IGS, "{menu}", track=5121, output-pid=5120',
        "menu-copy")
    require((root / "menu-copy/00000.5120.ig.pes").read_bytes() == ig, "IG timed PES changed")
    require(any(t["codingType"] == 145 and t["pid"] == 5120 for t in
                inspect(root / "menu-copy/00000.m2ts")["tracks"]), "IG signalling")
    # IG segment records enter the regular muxer, unlike the opaque clip PES above.
    records = b"".join(b"IG" + struct.pack(">II", tick, tick - 900) + segment
                       for tick, segment in [(90000, b"\x18\x01\x00" + bytes(range(256))), (180000, b"\x80\0\0")])
    (root / "menu.mnu").write_bytes(records)
    lines = f'{video}\n{audio}\nS_HDMV/IGS, "menu.mnu", lang=eng, output-pid=0x1401'
    job("--blu-ray", lines, "ig-disc")
    tracks = inspect(root / "ig-disc/BDMV/STREAM/00000.m2ts")["tracks"]
    require(any(t["codingType"] == 145 and t["pid"] == 5121 for t in tracks), "IG file PID reservation")
    print("15  IG descriptors, PID, PES payload and timestamps")

    pg = b"PG" + struct.pack(">II", 90000, 89100)
    sup = pg + bytes.fromhex("16000b0780043810000080000000") + pg + b"\x80\0\0"
    (root / "add.sup").write_bytes(sup)
    sub = 'S_HDMV/PGS, "add.sup", lang=zho'
    job(all_tracks, f'{sub}\n{audio}\nA_DTS, "a.dts"', "add")
    added = root / "add/00000.m2ts"
    result = json.loads(added.with_suffix(".json").read_text(encoding="utf-8"))
    require(result["insertedPackets"] and result["packetCount"] % 32 == 0, "packet placement and alignment")
    out = added.read_bytes()
    rows = {t["pid"]: t for t in result["tracks"]}
    for t in source["tracks"]:
        row = rows[t["pid"]]
        require(row["sha256"] == t["sha256"] and row["pesHeadersSha256"] == t["pesHeadersSha256"],
                "elementary or PES hash")
        before = (original[i:i+192] for i in packets(original, t["pid"]))
        after = (out[i:i+192] for i in packets(out, t["pid"]))
        require(list(before) == list(after), "source timestamps or packets changed")
    for pid, file in [(4354, "core.ac3"), (4355, "a.dts")]:
        require(rows[pid]["sha256"] == hashlib.sha256((root / file).read_bytes()).hexdigest(), "added ES")
    require(rows[4608]["firstPts"] == source["startPts"] + 90000, "SUP origin")
    require(result["entryPoints"] == source["entryPoints"], "lost EP_map entries")
    # The last source ATS can precede the final PES queue window. Exercise
    # supplemental data and PCR continuation without moving the source clock.
    extended = bytearray(info)
    seq = struct.unpack_from(">I", info, 8)[0]
    end = source["endPts"] + 2 * 90000
    struct.pack_into(">I", extended, seq + 22, end // 2)
    (root / "long.clpi").write_bytes(extended)
    (root / "tail.ac3").write_bytes((root / "core.ac3").read_bytes()[:1536])  # 384 kb/s, 32 ms
    shift = (end - source["startPts"]) // 90 - 32
    job(all_tracks + ' --clip-info="long.clpi"', f'A_AC3, "tail.ac3", timeshift={shift}ms', "tail")
    tail = inspect(root / "tail/00000.m2ts")
    last = next(t for t in tail["tracks"] if t["pid"] == 4354)
    require(tail["endPts"] == end and tail["startPts"] == source["startPts"]
            and last["firstPts"] == source["startPts"] + shift * 90 and not last["latePackets"]
            and last["sha256"] == hashlib.sha256((root / "tail.ac3").read_bytes()).hexdigest(),
            "the final audio frame must retain its payload and presentation timestamp")
    job(all_tracks, "\n".join(f"{sub}, output-pid={4608+i}" for i in range(24)), "large-pmt")
    large = root / "large-pmt/00000.m2ts"
    full = inspect(large)
    require(len(full["tracks"]) == 27, "multi-packet PMT")

    # A clip can end between packets of a repeated map. Retain the source
    # clock and packet count while replacing the last continuation with null.
    cut = root / "00041.m2ts"
    cut.with_suffix(".clpi").write_bytes(large.with_suffix(".clpi").read_bytes())
    data = bytearray(large.read_bytes())
    maps = list(packets(data, full["pmtPid"]))
    start, last = maps[-2:]
    require(data[start + 5] & 64 and not data[last + 5] & 64, "two-packet map")
    null = bytes.fromhex("471fff10") + b"\xff" * 184
    data[last + 4:last + 192] = null
    cut.write_bytes(data)
    partial = inspect(cut)
    require(partial["status"] == "warning" and partial["warnings"] == ["Incomplete final PMT repeat"]
            and partial["incompletePmtRepeat"]["receivedBytes"] == 183 and partial["tracks"] == full["tracks"],
            "incomplete PMT repeat must still verify every track")
    cut_opts = opts + f' --source-clip="{cut}"'
    job(cut_opts, "", "unchanged")
    require((root / "unchanged/00041.m2ts").read_bytes() == data, "identity with partial PMT repeat")
    job(cut_opts, sub, "rewritten")
    written = root / "rewritten/00041.m2ts"
    report = json.loads(written.with_suffix(".json").read_text(encoding="utf-8"))
    require(report["warnings"] == partial["warnings"] and all(t["verified"] for t in report["tracks"]),
            "preserved source PMT warning")
    checked = inspect(written)
    require(checked["status"] == "success" and len(checked["tracks"]) == 28, "complete regenerated PMT")

    changed = bytearray(data)
    changed[start + 14] ^= 2  # version_number
    cut.write_bytes(changed)
    inspect(cut, error="Incomplete or changed PMT")
    job(cut_opts, sub, "changed", "Incomplete or changed PMT")
    broken = bytearray(data)
    broken[maps[1] + 4:maps[1] + 192] = null
    cut.write_bytes(broken)
    inspect(cut, error="truncated section")
    broken = bytearray(data)
    broken[list(packets(data, 0))[-1] + 11] = 0xe0  # PAT spans the end of the clip
    cut.write_bytes(broken)
    inspect(cut, error="Incomplete PAT at end of clip")
    # Move the final start to the very last slot. The input is still a
    # matching repeat, but there is no room for a new complete map.
    require(pid_at(data, len(data) - 192) == 8191, "final padding slot")
    data[-188:] = data[start + 4:start + 192]
    data[start + 4:start + 192] = null
    cut.write_bytes(data)
    require(inspect(cut)["status"] == "warning", "final PMT start")
    job(cut_opts, sub, "no-space", "Insufficient capacity for the final output PMT")
    require(not (root / "no-space/00041.m2ts").exists(), "unverified output was published")
    print("16  Arrival schedule, complete source packets, SUP, AC-3, DTS and SHA-256")

    summary = inspect(added, deep=False)
    require("sha256" not in summary["tracks"][0], "basic verification")
    inspect(added, "--clip-buffers=100,100,100", error="buffer limit")
    inspect(added, "--clip-profile=uhd-high", error="profile")
    job(all_tracks + " --clip-profile=software", sub, "software")
    soft = root / "software/00000.m2ts"
    relaxed = inspect(soft, "--clip-profile=software")
    require(relaxed["rateLimit"] == 256000000 and relaxed["startPts"] == source["startPts"] and
            relaxed["endPts"] == source["endPts"], "software playback keeps clip clocks")
    inspect(soft, error="rate")
    job(all_tracks + " --clip-profile=software", sub + ", timeshift=-2000ms", "late", "Insufficient bandwidth")
    job(all_tracks, sub + ", timeshift=-2000ms", "clone", "Insufficient bandwidth")
    job(all_tracks + " --clip-buffers=100,100,100", sub, "clone", "buffer limit")
    require(clone.read_bytes() == original and clone.with_suffix(".clpi").read_bytes() == info, "output rollback")
    bad = root / "00042.m2ts"
    metadata = bad.with_suffix(".clpi")
    metadata.write_bytes(info)
    bad.write_bytes(original[:-192])
    inspect(bad, error="6144")
    wrong = bytearray(original)
    wrong[192:196] = wrong[:4]
    bad.write_bytes(wrong)
    inspect(bad, error="ATS")
    wrong = bytearray(original)
    pcr = list(packets(wrong, source["pcrPid"]))
    wrong[pcr[1] + 10:pcr[1] + 16] = wrong[pcr[0] + 10:pcr[0] + 16]
    bad.write_bytes(wrong)
    inspect(bad, error="PCR")
    wrong = bytearray(original)
    wrong[next(packets(wrong, 256)) + 24] ^= 1
    bad.write_bytes(wrong)
    inspect(bad, error="PSI CRC")
    bad.write_bytes(original)
    wrong = bytearray(info)
    prog = struct.unpack_from(">I", info, 12)[0]
    wrong[prog + 17] ^= 1
    metadata.write_bytes(wrong)
    inspect(bad, error="PMT and CLPI")
    wrong = bytearray(info)
    ep = struct.unpack_from(">I", info, 16)[0] + 6
    one = ep + struct.unpack_from(">I", info, ep + 10)[0]
    fine = one + struct.unpack_from(">I", info, one)[0]
    wrong[fine + 3] ^= 1
    metadata.write_bytes(wrong)
    inspect(bad, error="EP_map")
    job("--blu-ray", video + '\nA_MLP, "a.thd", merge-ac3-file="core.ac3"', "paired")
    pair = root / "paired/BDMV/STREAM/00000.m2ts"
    require(any(t.get("hasAc3Core") for t in inspect(pair)["tracks"]), "TrueHD companion")
    wrong = bytearray(pair.read_bytes())
    for i in packets(wrong, 4352):
        if not wrong[i + 5] & 64:
            continue
        start = i + 8 + (1 + wrong[i + 8] if wrong[i + 7] & 32 else 0)
        substream = start + 8 + wrong[start + 8]
        if wrong[substream] == 0x76:
            wrong[substream] = 0x72
    pair.write_bytes(wrong)
    inspect(pair, error="AC-3 companion")
    require(src.read_bytes() == original and clpi.read_bytes() == info, "source modified")
    print("17  Timing, buffers, alignment, PMT, CLPI, EP_map, companion and rollback")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="tsmuxer-clip-test-") as folder:
        check(Path(folder), Path(sys.argv[1]).resolve())
