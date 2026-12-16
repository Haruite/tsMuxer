#!/usr/bin/env python3
# Apache License 2.0, see LICENSE and NOTICE.
"""Exercise the native MPLS interval, STN and TextST paths on generated discs."""

import json
from pathlib import Path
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

    def author(name, tracks, options=""):
        meta = root / "author.meta"
        meta.write_text(f'MUXOPT --blu-ray --start-time=00:00:30.000 {options}\n'
                        f'V_MPEG4/ISO/AVC, "v.264", fps=24\n{tracks}\n', encoding="utf-8")
        invoke(meta, name)
        return root / name / "BDMV/PLAYLIST/00000.mpls"

    def demux(label, playlist, tracks, options="", code=0):
        dest = root / label
        dest.mkdir()
        meta = root / "job.meta"
        meta.write_text(f"MUXOPT --demux --demux-result=out.json {options}\n" +
                        "".join(f'{codec}, "{playlist}", {params}\n' for codec, params in tracks), encoding="utf-8")
        invoke(meta, dest, code=code)
        return json.loads((dest / "out.json").read_text(encoding="utf-8"))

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
    print("    Standalone M2TS reports with and without CLPI")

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

    # A missing PID can close the previous file before the reader notices the missing PlayItem.
    clip = raw.with_name("00002.m2ts")
    original = clip.read_bytes()
    damaged = bytearray(original)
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
    print("12  Shared input windows for adjacent and overlapping episodes")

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


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python scripts/check_playlist_demux.py path/to/tsmuxer")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="tsmuxer-playlist-") as directory:
        generate(Path(directory))
        check(Path(directory), binary)
