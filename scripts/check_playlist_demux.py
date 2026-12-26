#!/usr/bin/env python3
# Apache License 2.0, see LICENSE and NOTICE.
"""Exercise the native MPLS interval, STN and TextST paths on generated discs."""

import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from check_bluray_demux import generate, items


VIDEO = "V_MPEG4/ISO/AVC", "stn=video:1"
FIRST = "A_AC3", "stn=audio:1"
SECOND = "A_AC3", "stn=audio:2"
TRUEHD = "A_MLP", "stn=audio:1"
TEXT = "S_HDMV/TEXTST", "stn=pg:1"


def require(ok, reason):
    if not ok:
        raise AssertionError(reason)


def payload(result, r=0, t=0, p=0):
    row = result["ranges"][r]["tracks"][t]["parts"][p]
    return Path(row["path"]).read_bytes()


def crc32_mpeg(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04c11db7 if crc >> 31 else 0)) & 0xffffffff
    return crc.to_bytes(4, "big")


def rewrite(playlist, number, change):
    data = bytearray(playlist.read_bytes())
    for i, pos in reversed(list(enumerate(items(data)))):
        end = pos + 2 + struct.unpack_from(">H", data, pos)[0]
        change(data, i, pos, end)
    path = playlist.with_name(f"{number:05}.mpls")
    path.write_bytes(data)
    return path


def text_fixture(playlist):
    """Two native TextST subclips with different styles, separated by a real gap."""
    data = bytearray(playlist.read_bytes())
    ps, ms = struct.unpack_from(">II", data, 8)
    times = []
    for pos in items(data):
        times.append(struct.unpack_from(">I", data, pos + 14)[0])
        data[pos + 39:pos + 41] = bytes([1, 1])
        # Replace the second primary audio with an out-of-mux PG/TextST entry.
        data[pos + 82:pos + 98] = bytes.fromhex("09 02 00 00 18 00 00 00 00 00 05 92 01 65 6e 67")

    def segment(kind, body):
        return bytes([kind]) + struct.pack(">H", len(body)) + body

    def presentation(start, end, text):
        region = bytes([1, len(text)]) + text
        body = (start * 90000).to_bytes(5, "big") + (end * 90000).to_bytes(5, "big")
        return segment(0x82, body + b"\0\1\0\0" + len(region).to_bytes(2, "big") + region)

    sub = bytearray(b"\0\4\0\0\0\2")
    for clip, item in [(87, 0), (88, 2)]:
        sub += struct.pack(">H5s4s5xIIHI", 28, f"{clip:05}".encode(), b"M2TS", 45000, 315000,
                           item, times[item] + 45000)
        packets = bytearray()
        for seq, body in enumerate([segment(0x81, bytes([clip]) + bytes(12)),
                                    presentation(2, 4, b"hello"), presentation(5, 6, b"world")]):
            pes = b"\0\0\1\xbf" + len(body).to_bytes(2, "big") + body
            packets += bytes(4) + b"\x47\x58\0" + bytes([0x30 + seq, 183 - len(pes)]) + bytes(183 - len(pes)) + pes
        (playlist.parent.parent / f"STREAM/{clip:05}.m2ts").write_bytes(packets)
    data[ms:ms] = len(sub).to_bytes(4, "big") + sub
    data[ps + 8:ps + 10] = b"\0\1"
    struct.pack_into(">I", data, ps, ms - ps + len(sub))
    struct.pack_into(">I", data, 12, ms + len(sub) + 4)
    dest = playlist.with_name("00010.mpls")
    dest.write_bytes(data)
    return dest


def check(root, exe):
    def invoke(*args, code=0):
        p = subprocess.run([exe, *args], cwd=root, capture_output=True, timeout=60)
        require(p.returncode == code, (p.returncode, p.stdout[-400:], p.stderr[-250:]))
        return p.stdout

    def author(name, tracks, options="", fps="24"):
        meta = root / "author.meta"
        meta.write_text(f'MUXOPT --blu-ray --start-time=00:00:30.000 {options}\n'
                        f'V_MPEG4/ISO/AVC, "v.264", fps={fps}\n{tracks}\n', encoding="utf-8")
        invoke(meta, name)
        return root / name / "BDMV/PLAYLIST/00000.mpls"

    def demux(label, playlist, tracks, options="", code=0):
        dest = root / label
        dest.mkdir()
        meta = root / "job.meta"
        meta.write_text(f"MUXOPT --demux --demux-result=out.json {options}\n" +
                        "".join(f'{codec}, "{playlist}", {params}\n' for codec, params in tracks), encoding="utf-8")
        output = invoke(meta, dest, code=code)
        report = json.loads((dest / "out.json").read_text(encoding="utf-8"))
        lines = [line for line in output.splitlines() if line.endswith(b"% complete")]
        require(all(re.fullmatch(rb"\d{1,3}\.\d% complete", line) for line in lines), (label, lines))
        values = [float(line.split(b"%")[0]) for line in lines]
        require(values == sorted(set(values)) and all(v <= 100 for v in values), (label, values))
        require((100 in values) == (code == 0), (label, "completion status", values))
        if report.get("readBytes"):
            require(values and values[0] < 100, (label, "missing read progress"))
        return report

    def swap(data, i, pos, end):
        if i in (1, 3):
            data[end - 32:end] = data[end - 16:end] + data[end - 32:end - 16]

    def share(data, i, pos, end):
        data[end - 14:end - 12] = data[end - 30:end - 28]

    def hide(data, i, pos, end):
        if i in (1, 2):
            data[pos + 39] = 1
            del data[end - 16:end]
            for offset, fmt in [(pos, ">H"), (pos + 34, ">H"), (struct.unpack_from(">I", data, 8)[0], ">I"),
                                (12, ">I"), (16, ">I")]:
                value = struct.unpack_from(fmt, data, offset)[0]
                if value:
                    struct.pack_into(fmt, data, offset, value - 16)

    disc = author("split disc", 'A_AC3, "core.ac3", lang=eng\nA_AC3, "second.ac3", lang=jpn',
                  "--split-duration=4s --custom-chapters=00:00:00.000;00:00:04.000;00:00:08.000;00:00:12.000")
    full = demux("full", disc, [VIDEO, FIRST, SECOND])
    source = [payload(full, 0, i) for i in range(3)]
    require(source[1:] == [(root / f).read_bytes() for f in ("core.ac3", "second.ac3")], "full audio bytes")
    last = demux("last", disc, [VIDEO, FIRST], "--playlist-start=1080000 --playlist-end=1440000")
    require(last["readWindows"] == 1 and last["reads"][0]["path"].endswith("00003.m2ts"), "unselected input")
    require(last["ranges"][0]["tracks"][0]["parts"][0]["frames"] == 96, "last clip frame count")
    require(last["ranges"][0]["chapters"] == [0], "chapter positions")
    require(payload(last, t=1) == source[1][375 * 1536:], "last clip bytes")
    print("06  Original playlist clock, clip selection and chapter offsets")

    changed = rewrite(disc, 1, swap)
    switched = demux("swap", changed, [FIRST, SECOND, ("A_AC3", "track=4352")])
    block = 125 * 1536
    for track in range(2):
        expected = b"".join(source[1 + ((i + track) % 2)][i * block:(i + 1) * block if i < 3 else None]
                            for i in range(4))
        require(payload(switched, t=track) == expected, "PID switch")
    require(payload(switched, t=2) == source[1], "physical selector changed")
    shared = demux("shared", rewrite(disc, 2, share), [FIRST, SECOND])
    require(payload(shared) == payload(shared, t=1) == source[1], "shared PID")
    print("07  Per-PlayItem STN selections and shared physical PIDs")

    hidden = rewrite(disc, 3, hide)
    report = demux("gaps", hidden, [SECOND, ("A_AC3", "track=4353")])
    logical = report["ranges"][0]["tracks"][0]
    require(logical["gaps"] == [{"start": 360000, "end": 1080000}], "gap clock")
    require(payload(report) == source[2][:block] and payload(report, p=1) == source[2][3 * block:], "gap output")
    require(payload(report, t=1) == source[2], "physical PID hidden by STN")
    gap_only = demux("gap only", hidden, [SECOND], "--playlist-ranges=360000:720000,1080000:1440000")
    require(gap_only["ranges"][0]["status"] == "empty" and gap_only["ranges"][1]["status"] == "success",
            "an absent episode should not invalidate the other episodes")
    print("08  Continuous pieces before and after undeclared intervals")

    listing = json.loads(invoke("--json", hidden))
    slot = next(s for s in listing["logicalTracks"] if s["category"] == "audio" and s["number"] == 2)
    require([s["pid"] for s in slot["occurrences"]] == [4353, None, None, 4353], "STN listing")
    require(4353 in [s["pid"] for s in listing["playItems"][1]["hiddenStreams"]], "hidden stream")
    require(listing["playlistDuration"] == 1440000 and report["timeBase"] == 90000, "time base")
    print("09  Logical track, physical track and result JSON")

    raw = disc.parent.parent / "STREAM/00000.m2ts"
    physical = [("V_MPEG4/ISO/AVC", "track=4113"), ("A_AC3", "track=4352")]
    single = demux("standalone", raw, physical, "--check-pmt")
    audio = single["ranges"][0]["tracks"][1]["parts"][0]
    require(not single["durationEstimated"] and single["duration"] == 360000, "CLPI timebase")
    require(payload(single, t=1) == source[1][:block] and audio["channels"] == 2 and
            audio["samples"] == 4 * audio["sampleRate"], "standalone audio report")
    detached = root / "without clip info.m2ts"
    detached.write_bytes(raw.read_bytes())
    loose = demux("detached", detached, physical, "--check-pmt")
    require(loose["durationEstimated"] and payload(loose) == payload(single) and
            payload(loose, t=1) == payload(single, t=1), "no synthetic tail from PCR")
    packets = detached.read_bytes()
    detached.write_bytes(b"".join(packets[pos+4:pos+192] for pos in range(0, len(packets), 192)))
    plain = demux("188 byte packets", detached, physical, "--check-pmt")
    require(plain["duration"] == loose["duration"] and plain["readBytes"] == detached.stat().st_size and
            all(payload(plain, t=i) == payload(loose, t=i) for i in range(2)), "188-byte TS in an M2TS file")
    print("    Standalone M2TS reports with and without CLPI")

    # Generic TS muxing keeps ISO stream types. Add the four-byte M2TS prefix ourselves.
    for encoder, codec, rate in (("aac", "A_AAC", 48000), ("mp2", "A_MP3", 48000), ("mp2", "A_MP3", 24000),
                                 ("mpeg1video", "V_MPEG-2", 0)):
        label = f"{encoder}-{rate}"
        args = ["-i", "core.ac3", "-ar", str(rate), "-c:a", encoder] if rate else ["-i", "v.264", "-c:v", encoder]
        packets = bytearray(subprocess.check_output(["ffmpeg", "-v", "error", *args, "-t", "2", "-muxrate",
                                                     "8000000", "-f", "mpegts", "-"], cwd=root))
        if not rate or rate == 24000:
            for pos in range(0, len(packets), 188):
                if struct.unpack_from(">H", packets, pos + 1)[0] & 8191 == 4096:
                    start = pos + 5 + packets[pos + 4]
                    end = start + 3 + (struct.unpack_from(">H", packets, start + 1)[0] & 4095)
                    packets[start + 12 + (struct.unpack_from(">H", packets, start + 10)[0] & 4095)] = 4 if rate else 1
                    packets[end-4:end] = crc32_mpeg(packets[start:end-4])
        path = root / (label + ".m2ts")
        path.write_bytes(b"".join(struct.pack(">I", p) + packets[p:p+188] for p in range(0, len(packets), 188)))
        result = demux(label, path, [(codec, "track=256")], "--check-pmt")
        part = result["ranges"][0]["tracks"][0]["parts"][0]
        reference = subprocess.check_output(["ffmpeg", "-v", "error", "-i", path, "-map", "0:0", "-c", "copy",
                                             "-f", "data", "-"])
        require(payload(result) == reference, label)
        if rate:
            pcm = subprocess.check_output(["ffmpeg", "-v", "error", "-i", path, "-f", "s16le", "-"])
            require((part["channels"], part["sampleRate"], part["samples"]) == (2, rate, len(pcm)//4), label)
    print("    MPEG-1 video, MPEG audio and ADTS sample counts")

    failure = demux("failure", disc, [VIDEO, TRUEHD, SECOND], code=2)
    require(failure["status"] == "partial" and payload(failure) == source[0] and
            payload(failure, t=2) == source[2], "unaffected outputs")
    error = failure["ranges"][0]["tracks"][1]["parts"][0]
    require(error["status"] == "failed" and error["failedPid"] == 4352 and "error" in error, "error location")
    missing = demux("missing", disc.with_name("99999.mpls"), [VIDEO], code=2)
    require(missing["status"] == "failed" and missing["sourceErrors"], "source error")
    def conflict(data, i, pos, end):
        data[end - 21] = 0x82  # DTS in STN, AC-3 in the PMT

    mismatch = demux("mismatch", rewrite(disc, 7, conflict), [VIDEO, ("A_DTS", "stn=audio:1")],
                     "--check-pmt", code=2)
    bad = mismatch["ranges"][0]["tracks"][1]
    require(bad.get("error") and not bad["parts"] and payload(mismatch) == source[0], "fatal PMT conflict")
    detail = bad["conflict"]
    require(any(issue["kind"] == "streamTypeConflict" and issue["pid"] == 4352 for issue in mismatch["issues"]),
            "report conflicting STN declarations")
    require((detail["pid"], detail["playItem"], detail["table"], detail["actual"], detail["expected"]) ==
            (4352, 0, "PMT", "ac3", "dts"), "STN conflict location and codec names")

    def change_slot(data, i, pos, end):
        if i == 2:
            conflict(data, i, pos, end)

    altered = rewrite(disc, 8, change_slot)
    changes = demux("STN conflict", altered, [VIDEO])
    issue, = changes["issues"]
    require((issue["kind"], issue["selector"], issue["referencePlayItem"], issue["playItem"],
             issue["reference"]["codec"], issue["declaration"]["codec"]) ==
            ("declarationConflict", "audio:1", 0, 2, "ac3", "dts"), "conflicting slot across PlayItems")
    unaffected = demux("outside selection", altered, [VIDEO], "--check-pmt --playlist-end=720000")
    require(not unaffected["issues"], "no issues from unrelated PlayItems")

    # A missing PID can close the previous file before the reader notices the missing PlayItem.
    clip = raw.with_name("00002.m2ts")
    original = clip.read_bytes()
    damaged = bytearray(original)
    # Change only the PMT. All PES for the original STN slot remain present.
    for offset in range(0, len(damaged), 192):
        if struct.unpack_from(">H", damaged, offset + 5)[0] & 8191 == 256:
            start = offset + 9 + damaged[offset + 8]
            end = start + 3 + (struct.unpack_from(">H", damaged, start + 1)[0] & 4095)
            damaged[damaged.index(b"\x81\xf1\x01", start, end) + 2] = 8
            damaged[end-4:end] = crc32_mpeg(damaged[start:end-4])
    clip.write_bytes(damaged)
    omitted = demux("unlisted", disc, [VIDEO, SECOND], "--check-pmt")
    recovered = omitted["ranges"][0]["tracks"][1]["parts"][0]["occurrences"]
    require(payload(omitted, t=1) == source[2] and recovered[2]["pmtMissing"], "recover a PID omitted by PMT")
    for offset in range(0, len(damaged), 192):
        if struct.unpack_from(">H", damaged, offset + 5)[0] & 8191 == 4353:
            damaged[offset + 5:offset + 7] = b"\x1f\xff"
    clip.write_bytes(damaged)
    lost = demux("lost", disc, [SECOND], "--check-pmt", code=2)
    clip.write_bytes(original)
    failed = lost["ranges"][0]["tracks"][0]["parts"][-1]
    require(failed["failedPlayItem"] == 2 and [o["playItem"] for o in failed["occurrences"]] == [2, 3],
            "retry ranges must include the missing PlayItem")
    print("10  Track error isolation, transport conflicts and missing input")

    sub = text_fixture(disc)
    text = demux("text", sub, [VIDEO, FIRST, TEXT])
    require(payload(text) == source[0], "TextST changed video")
    require(json.loads(invoke("--json", sub))["subPaths"][0]["items"][1]["start"] == 810000, "SubPath times")
    independent = demux("sub-clock", sub, [TEXT], "--subpath-clock=0")
    require(independent["subPathClock"] == 0 and independent["duration"] == 1080000, "SubPath clock duration")
    sub_range = independent["ranges"][0]
    require(not sub_range.get("chapters") and
            [p["start"] for p in sub_range["tracks"][0]["parts"]] == [0, 540000], "independent SubPlayItems")
    tracks = text["ranges"][0]["tracks"][2]["parts"]
    require([p["start"] for p in tracks] == [90000, 810000], "SubPlayItem clock")
    require(tracks[0]["styleHash"] != tracks[1]["styleHash"], "distinct TextST styles")
    for i, p in enumerate(tracks):
        require((p["cueStart"], p["cueEnd"]) == (90000, 450000), "local TextST cue bounds")
        data = Path(p["path"]).read_bytes()
        require(b"S_HDMV/TEXTST" in data and b"\x81\x00\x0d" + bytes([87 + i]) in data, "style segment")
        require(b"hello" in data and b"world" in data, "missing TextST blocks")
        times = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries", "packet=pts_time,duration_time",
                                         "-of", "csv=p=0", p["path"]]).decode().splitlines()
        require(times == ["1.000000,2.000000", "4.000000,1.000000"], "TextST timestamps")
    cut_text = demux("text cut", sub, [TEXT], "--playlist-start=225000 --playlist-end=450000")
    cut_file = cut_text["ranges"][0]["tracks"][0]["parts"][0]["path"]
    times = subprocess.check_output(["ffprobe", "-v", "error", "-show_entries", "packet=pts_time,duration_time",
                                     "-of", "csv=p=0", cut_file]).decode().splitlines()
    require(times == ["0.000000,1.500000"], "clipped TextST presentation")
    print("11  Independent TextST styles, timing and Matroska blocks")

    single = author("single", 'A_MLP, "a.thd", merge-ac3-file="core.ac3"')
    multi = demux("episodes", single, [VIDEO, TRUEHD],
                  "--playlist-ranges=0:360000,360000:720000,720000:1080000,1080000:1440000,90000:450000")
    require(multi["readWindows"] == 1, "the same window was read twice")
    require(b"".join(payload(multi, r=i) for i in range(4)) == source[0], "adjacent video")
    require(b"".join(payload(multi, r=i, t=1) for i in range(4)) == (root / "a.thd").read_bytes(), "adjacent audio")
    alone = demux("control", single, [VIDEO, TRUEHD], "--playlist-range=90000:450000")
    require(payload(multi, 4) == payload(alone) and payload(multi, 4, 1) == payload(alone, 0, 1),
            "overlapping range differs from independent output")
    require(multi["ranges"][4]["tracks"][1]["parts"][0]["samples"] == 192000, "sample count")
    # An alternate playlist still names the clock from before the clip was remuxed.
    def old_clock(data, i, pos, end):
        start, stop = struct.unpack_from(">II", data, pos + 14)
        struct.pack_into(">II", data, pos + 14, 0, stop - start)
        marks = struct.unpack_from(">I", data, 12)[0]
        for j in range(struct.unpack_from(">H", data, marks + 4)[0]):
            at = marks + 10 + j * 14
            struct.pack_into(">I", data, at, struct.unpack_from(">I", data, at)[0] - start)

    stale = rewrite(single, 8, old_clock)
    fixed = demux("rebased", stale, [VIDEO, TRUEHD], "--playlist-ranges=0:1440000,90000:450000")
    require(fixed["ranges"][0]["chapters"] == [0] and payload(fixed) == source[0] and
            payload(fixed, t=1) == (root / "a.thd").read_bytes(), "whole clip on the old clock")
    require(all(payload(fixed, 1, t) == payload(alone, 0, t) for t in range(2)), "rebased partial range")
    occurrence = fixed["ranges"][1]["tracks"][0]["parts"][0]["occurrences"][0]
    require(occurrence["in"] == occurrence["clipStart"] + 90000, "source clock in the report")
    clock, = fixed["issues"]
    require(clock["kind"] == "clockMismatch" and clock["appliedShift"] == 2700000 and clock["playlistIn"] == 0,
            "one clock correction per PlayItem")
    # A shorter out-of-bounds edit is not evidence for a whole-clip clock change.
    invalid = rewrite(stale, 9, lambda data, i, pos, end: struct.pack_into(">I", data, pos + 18, 45000))
    require(demux("out of bounds", invalid, [VIDEO], code=2)["status"] == "failed", "unsafe cut rebased")
    print("    Alternate playlist clock, subrange offsets and invalid cut rejection")

    def drop_index(playlist, stem):
        for folder in ("CLIPINF", "BACKUP/CLIPINF"):
            (playlist.parents[1] / folder / f"{stem}.clpi").unlink()

    unindexed = author("unindexed", 'A_AC3, "core.ac3"')
    reference = demux("indexed range", unindexed, [VIDEO, FIRST], "--playlist-range=180000:720000")
    drop_index(unindexed, "00000")
    recovered = demux("rebuilt", unindexed, [VIDEO, FIRST], "--check-pmt --playlist-ranges=0:1440000,180000:720000")
    require(recovered["readWindows"] == 1 and [payload(recovered, t=t) for t in range(2)] == source[:2],
            "whole clip without CLPI")
    require(all(payload(recovered, 1, t) == payload(reference, 0, t) for t in range(2)), "cut without CLPI")
    for label, choices in (("audio first", [FIRST, VIDEO]), ("audio only", [FIRST])):
        require(payload(demux(label, unindexed, choices)) == source[1], "audio tail depends on video selection")
    drop_index(disc, "00001")
    rebuilt = demux("missing middle index", disc, [VIDEO, FIRST], "--check-pmt")
    require([payload(rebuilt, t=t) for t in range(2)] == source[:2], "middle clip without CLPI")

    # Split one clip inside a GOP. The internal boundary must not repeat the GOP.
    data = bytearray(single.read_bytes())
    ps = struct.unpack_from(">I", data, 8)[0]
    pos = next(items(data))
    length = 2 + struct.unpack_from(">H", data, pos)[0]
    entry = data[pos:pos + length]
    data[pos:pos] = entry
    struct.pack_into(">H", data, ps + 6, 2)
    edge = struct.unpack_from(">I", entry, 14)[0] + 202500
    struct.pack_into(">I", data, pos + 18, edge)
    struct.pack_into(">I", data, pos + length + 14, edge)
    for offset in (ps, 12, 16):
        value = struct.unpack_from(">I", data, offset)[0]
        if value:
            struct.pack_into(">I", data, offset, value + length)
    continuous = single.with_name("00006.mpls")
    continuous.write_bytes(data)
    joined = demux("continuous", continuous, [VIDEO, TRUEHD])
    require(joined["readWindows"] == 1 and payload(joined) == source[0], "GOP duplicated at a PlayItem boundary")
    require(payload(joined, t=1) == (root / "a.thd").read_bytes(), "audio changed at internal boundary")
    trimmed = demux("trim end", single, [VIDEO], "--playlist-ranges=0:405000,405000:1440000")
    covered = demux("cover end", single, [VIDEO], "--playlist-range=0:405000 --cut-pictures=cover")
    require([r["tracks"][0]["frames"] for r in trimmed["ranges"]] == [108, 288] and
            covered["ranges"][0]["tracks"][0]["frames"] == 120 and payload(covered).startswith(payload(trimmed)),
            "trimmed end and explicit complete GOP coverage")
    print("12  Shared input windows for adjacent and overlapping episodes")

    def display(second, visible):
        stamp = b"PG" + struct.pack(">II", second * 90000, second * 90000 - 900)
        pcs = bytes.fromhex("050002d0200000800000") + bytes([visible]) + bytes(8 if visible else 0)
        segments = [(0x16, pcs)]
        if visible:
            segments += [(0x17, bytes.fromhex("01000000000000020001")),
                         (0x14, bytes.fromhex("000001eb8080ff")),
                         (0x15, bytes.fromhex("000000c00000080002000101010000"))]
        return b"".join(stamp + struct.pack(">BH", kind, len(data)) + data
                        for kind, data in [*segments, (0x80, b"")])

    (root / "long.sup").write_bytes(display(1, True) + display(9, False))
    pg = author("long display", 'S_HDMV/PGS, "long.sup", lang=eng')
    pg_tracks = [("S_HDMV/PGS", "stn=pg:1, no-forced-track")]
    sub = demux("active", pg, pg_tracks, "--playlist-ranges=540000:720000,900000:945000")
    active = payload(sub)
    require(active[:6] == b"PG" + bytes(4) and active[23] == 1 and
            bytes.fromhex("15000f000000c0") in active and sub["ranges"][1]["status"] == "empty",
            "active and cleared PGS at the boundary")
    multi = demux("active shared", pg, pg_tracks, "--playlist-ranges=0:540000,540000:720000")
    require(payload(multi, 1) == active, "PGS state depends on shared reads")
    print("    Long PGS display across a cut and explicit clear")

    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=351:sample_rate=48000:duration=16",
                    "-ac", "2", "-c:a", "pcm_s24le", "tone.wav"], cwd=root, check=True)
    pcm = author("pcm", 'A_LPCM, "tone.wav"', "--split-duration=4s")
    wave = demux("w64", pcm, [("A_LPCM", "stn=audio:1, w64")])
    part = wave["ranges"][0]["tracks"][0]["parts"][0]
    require((part["channels"], part["bitsPerSample"], part["samples"]) == (2, 24, 768000), "PCM metadata")
    output = part["path"]

    def decoded(audio):
        return subprocess.check_output(["ffmpeg", "-v", "error", "-xerror", "-i", audio, "-f", "s24le", "-"])

    require(decoded(output) == decoded(root / "tone.wav"), "LPCM byte order")
    print("    24-bit Blu-ray LPCM to Wave64")

    # A future reference can be decoded ahead of several selected B pictures.
    y4m = subprocess.check_output(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                                   "testsrc2=size=320x180:rate=24:duration=3", "-f", "yuv4mpegpipe", "-"])
    subprocess.run(["x264", "--no-progress", "--log-level", "error", "--demuxer", "y4m", "--preset", "veryfast",
                    "--bframes", "3", "--b-adapt", "0", "--keyint", "24", "--min-keyint", "24", "--open-gop",
                    "--scenecut", "0", "--aud", "-o", "v.264", "-"], input=y4m, cwd=root, check=True)
    reordered = author("reordered", "")
    cuts = [2, 47, 48, 50]
    result = demux("b pictures", reordered, [VIDEO], "--playlist-ranges=" + ",".join(f"0:{k*3750}" for k in cuts))

    def pictures(path):
        data = subprocess.check_output(["ffmpeg", "-v", "error", "-xerror", "-i", path, "-f", "framemd5", "-"])
        return [line.rsplit(b",", 1)[1] for line in data.splitlines() if not line.startswith(b"#")]

    original = pictures(root / "v.264")
    for frame, row in zip(cuts, result["ranges"]):
        kept = pictures(row["tracks"][0]["parts"][0]["path"])
        require(frame <= len(kept) <= frame + 4 and kept == original[:len(kept)], "open GOP lost or skipped pictures")
    print("    Open GOP presentation order at B-picture cuts")

    def chapter_disc(name, gop):
        # Frames 12 and 36 have odd 90 kHz timestamps. Store their 45 kHz
        # chapter marks one tick early and one tick late respectively.
        subprocess.run(["x264", "--no-progress", "--log-level", "error", "--demuxer", "y4m", "--preset", "veryfast",
                        "--keyint", "12", "--min-keyint", "12", "--scenecut", "0", "--aud", *gop, "-o", "v.264", "-"],
                       input=y4m, cwd=root, check=True)
        playlist = author(name, "", "--custom-chapters=00:00:00.000;00:00:00.500;00:00:01.500", fps="24000/1001")
        data = bytearray(playlist.read_bytes())
        origin = struct.unpack_from(">I", data, next(items(data)) + 14)[0]
        marks = struct.unpack_from(">I", data, 12)[0]
        require(struct.unpack_from(">H", data, marks + 4)[0] == 3, "chapter clock fixture")
        for i, tick in enumerate((45044, 135136), 1):
            struct.pack_into(">I", data, marks + 10 + i * 14, origin + tick // 2)
        playlist.write_bytes(data)
        return playlist

    rounded = chapter_disc("chapter clock", ["--bframes", "0"])
    uncut = payload(demux("chapter uncut", rounded, [VIDEO]))
    windows = "--playlist-ranges=0:45044,45044:135136,135136:270270"
    for mode in ("trim", "cover", "inside"):
        result = demux("chapter " + mode, rounded, [VIDEO], windows + " --cut-pictures=" + mode)
        ranges = result["ranges"]
        require([r["outputStart"] for r in ranges] == [0, 45045, 135135] and
                [r["tracks"][0]["frames"] for r in ranges] == [12, 24, 36] and
                all(r["chapters"] == [0] for r in ranges), ("chapter rounding", mode, ranges))
        require(b"".join(payload(result, i) for i in range(3)) == uncut,
                "chapter cuts must not repeat or lose pictures")
    manual = demux("manual cut", rounded, [VIDEO], "--playlist-range=225224:270270")
    require(manual["ranges"][0]["outputStart"] == 180180, "unmarked cut snapped to a later IDR")
    drop_index(rounded, "00000")
    rebuilt = demux("rounded without CLPI", rounded, [VIDEO], windows + " --no-chapters")
    require([r["outputStart"] for r in rebuilt["ranges"]] == [0, 45045, 135135] and
            all("chapters" not in r for r in rebuilt["ranges"]), "rounding with rebuilt index")
    open_gop = chapter_disc("open chapters", ["--bframes", "3", "--b-adapt", "0", "--open-gop"])
    first, last = demux("non-IDR chapters", open_gop, [VIDEO],
                        "--playlist-ranges=45044:270270,135136:270270")["ranges"]
    require(first["outputStart"] == 0 and last["outputStart"] == 135135 and last["chapters"] == [1],
            "a non-IDR picture changed a chapter cut")
    print("    Chapter rounding at verified IDRs, open GOPs, manual cuts and rebuilt index")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python scripts/check_playlist_demux.py path/to/tsmuxer")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="tsmuxer-playlist-") as directory:
        generate(Path(directory))
        check(Path(directory), binary)
