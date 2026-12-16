#!/usr/bin/env python3
# Apache License 2.0, see LICENSE and NOTICE.
"""Generate small Blu-ray sources and check MPLS demux against the elementary streams."""

import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


VIDEO = 'V_MPEG4/ISO/AVC, "{}", track=4113'
LOSSLESS = 'A_MLP, "{}", track=4352'
DROP = 'A_AC3, "{}", track=4352, drop-ac3-core'
AC3 = 'A_AC3, "{}", track=4352'
SECOND = 'A_AC3, "{}", track=4353'
DTS = 'A_DTS, "{}", track=4352'


def generate(root):
    ffmpeg = ["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i"]
    with subprocess.Popen(ffmpeg + ["testsrc2=size=1280x720:rate=24:duration=16", "-f", "yuv4mpegpipe", "-"],
                          stdout=subprocess.PIPE) as video:
        subprocess.run(["x264", "--no-progress", "--log-level", "error", "--demuxer", "y4m",
                        "--preset", "ultrafast", "--keyint", "24", "--min-keyint", "24", "--scenecut", "0",
                        "--bluray-compat", "--aud", "--level", "4.1", "--vbv-maxrate", "28000",
                        "--vbv-bufsize", "28000", "-o", "v.264", "-"], stdin=video.stdout, cwd=root, check=True)
        video.stdout.close()
        if video.wait():
            raise RuntimeError("video generation failed")
    for hz, options in [(440, "ac3 -b:a 384k core.ac3"), (880, "ac3 -b:a 384k second.ac3"),
                        (330, "truehd -strict -2 -f truehd a.thd"), (521, "dca -strict -2 -b:a 768k -f dts a.dts")]:
        subprocess.run(ffmpeg + [f"sine=frequency={hz}:sample_rate=48000:duration=16", "-ac", "2", "-c:a"]
                       + options.split(), cwd=root, check=True)


def items(data):
    """Offsets of the PlayItems of a generated MPLS, including their length field."""
    playlist = struct.unpack_from(">I", data, 8)[0]
    pos = playlist + 10
    for _ in range(struct.unpack_from(">H", data, playlist + 6)[0]):
        yield pos
        pos += 2 + struct.unpack_from(">H", data, pos)[0]


def audio_packets(data):
    for i in range(0, len(data), 192):
        ts = i + 4
        if not data[ts + 1] & 64 or struct.unpack_from(">H", data, ts + 1)[0] & 8191 != 4352:
            continue
        pes = ts + 4
        if data[ts + 3] & 32:
            pes += 1 + data[pes]
        yield i, pes + 9 + data[pes + 8]


def check(root, exe):
    def run(*args, error=None):
        result = subprocess.run([exe, *args], cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=60, encoding="utf-8", errors="replace")
        if (error is None and result.returncode) or (error and (not result.returncode or error not in result.stdout)):
            raise RuntimeError(result.stdout)
        return result.stdout

    def author(name, tracks, split=""):
        meta = root / "mux.meta"
        meta.write_text(f'MUXOPT --blu-ray --start-time=00:00:30.000 {split}\n'
                        f'V_MPEG4/ISO/AVC, "v.264", fps=24\n{tracks}\n', encoding="utf-8")
        run(meta, name)
        return root / name / "BDMV/PLAYLIST/00000.mpls"

    def demux(name, source, *tracks, error=None):
        meta = root / "demux.meta"
        meta.write_text("MUXOPT --demux --no-chapters --playlist-clips=played\n" +
                        "".join(track.format(source) + "\n" for track in tracks), encoding="utf-8")
        out = root / name
        out.mkdir()
        run(meta, out, error=error)
        return {p.suffix: p.read_bytes() for p in out.iterdir()}

    def same(label, actual, expected):
        if not expected or actual != expected:
            raise AssertionError(f"{label}: got {len(actual)} bytes, expected {len(expected)}")

    paired = 'A_MLP, "a.thd", merge-ac3-file="core.ac3"'
    second = '\nA_AC3, "second.ac3"'
    marks = "--custom-chapters=00:00:00.000;00:00:04.000;00:00:08.000;00:00:12.000"
    mixed = author("mixed", 'A_AC3, "core.ac3"' + second, "--split-duration=4s " + marks)
    other = author("other", paired + second, "--split-duration=4s")
    reference = demux("control", mixed, VIDEO, SECOND)
    # Replace only the second clip and its matching PlayItem. The first audio PID changes codec.
    data = bytearray(mixed.read_bytes())
    alt = other.read_bytes()
    a, b = list(items(data)), list(items(alt))
    if len(a) != 4 or a != b:
        raise AssertionError("expected four matching clip boundaries")
    data[a[1]:a[2]] = alt[b[1]:b[2]]
    mixed.write_bytes(data)
    for filename in ("STREAM/00001.m2ts", "CLIPINF/00001.clpi"):
        shutil.copyfile(other.parent.parent / filename, mixed.parent.parent / filename)
    listing = json.loads(run("--json", mixed))
    if len(listing["clips"]) != 4 or listing["chapters"] != [0, 4, 8, 12]:
        raise AssertionError("listing lost a PlayItem or chapter")
    out = demux("selected", mixed, VIDEO, SECOND)
    same("video", out[".264"], reference[".264"])
    same("second audio", out[".ac3"], (root / "second.ac3").read_bytes())
    demux("conflict", mixed, VIDEO, AC3, error="PID 4352")
    # Change the AVC frame-rate field in the second PlayItem only.
    data[data.index(b"\x05\x1b\x52", a[1], a[2]) + 2] = 0x53
    mixed.write_bytes(data)
    same("audio only", demux("audio", mixed, SECOND)[".ac3"], reference[".ac3"])
    demux("video-conflict", mixed, VIDEO, error="PID 4113")
    print("01  Unselected PID changes, selected PID conflicts and chapters")

    pair = author("pair", paired)
    plain = author("plain", 'A_MLP, "a.thd"')
    original = (root / "a.thd").read_bytes()
    damaged = root / "damaged.m2ts"
    raw = (pair.parent.parent / "STREAM/00000.m2ts").read_bytes()
    # Drop the TS packet with the 162nd AC-3 PES header, leaving its continuations.
    at = [i for i, pos in audio_packets(raw) if raw[pos:pos + 2] == b"\x0b\x77"][161]
    damaged.write_bytes(raw[:at] + raw[at + 192:])
    same("damaged core", demux("lossless", damaged, DROP)[".thd"], original)
    split = demux("split", pair, AC3 + ", split-ac3-core")
    same("split TrueHD", split[".thd"], original)
    same("split AC-3", split[".ac3"], (root / "core.ac3").read_bytes())
    # The final unit of a clip claims two bytes more than the PES carries. The
    # first major sync of the next clip must survive intact.
    clip = other.parent.parent / "STREAM/00000.m2ts"
    raw = bytearray(clip.read_bytes())
    pos = [p for _, p in audio_packets(raw) if raw[p - 1] == 0x72][-1]
    raw[pos + 1] += 1
    clip.write_bytes(raw)
    same("repaired length", demux("seam", other, DROP)[".thd"], original)
    raw[pos + 1] -= 1
    print("02  Lost core header, intact split and corrected TrueHD size")

    # At 48 kHz one TrueHD access unit holds 40 samples. Compare the bytes, not just the duration.
    offsets = [0]
    while offsets[-1] < len(original):
        size = (struct.unpack_from(">H", original, offsets[-1])[0] & 4095) * 2
        if size < 8:
            raise AssertionError("invalid access unit")
        offsets.append(offsets[-1] + size)
    # Lose 100 ms before the join, leaving the AC-3 companion intact.
    packets = [(i, p) for i, p in audio_packets(raw) if raw[p - 1] == 0x72]
    damaged_clip = bytearray(raw)
    for i, _ in packets[-120:]:
        damaged_clip[i + 5:i + 7] = b"\x1f\xff"  # null packet
    clip.write_bytes(damaged_clip)
    before, after = original[:offsets[4680]], original[offsets[4800]:]
    same("opt-out", demux("unfilled", other, DROP + ", no-truehd-repair")[".thd"], before + after)

    # Identical clocks and PID but a different payload at the seam must not authorize a splice.
    alternate = clip.with_name("00099.m2ts")
    infos = clip.parent.parent / "CLIPINF"
    shutil.copyfile(infos / "00000.clpi", infos / "00099.clpi")
    decoy = bytearray(raw)
    decoy[packets[-121][1] + 7] ^= 1
    alternate.write_bytes(decoy)
    fixed = demux("padded", other, LOSSLESS)[".thd"]
    same("pre-gap bytes", fixed[:len(before)], before)
    same("post-gap bytes", fixed[-len(after):], after)
    decoded = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-f", "truehd", "-i", "-",
                              "-f", "s32le", "-"], input=fixed, stdout=subprocess.PIPE, check=True).stdout
    if len(decoded) != 16 * 48000 * 8 or any(decoded[4680 * 320:4800 * 320]):
        raise AssertionError("expected exactly 100 ms of digital silence with no drift")

    alternate.write_bytes(raw)
    same("verified alternate", demux("recovered", other, DROP)[".thd"], original)
    # The direct M2TS path takes its end time from the CLPI next to the clip.
    same("direct M2TS repair", demux("direct", clip, DROP)[".thd"], original[:offsets[4800]])
    # Drop a packet in the middle of a dependent group. Keep everything before
    # the hole, pad to the next major sync, and keep all subsequent groups.
    intact = bytearray((pair.parent.parent / "STREAM/00000.m2ts").read_bytes())
    i, _ = [(i, p) for i, p in audio_packets(intact) if intact[p - 1] == 0x72][4801]
    interrupted = root / "interrupted.m2ts"
    interrupted.write_bytes(intact[:i] + intact[i + 192:])
    padded = demux("interrupted", interrupted, DROP)[".thd"]
    same("before lost AU", padded[:offsets[4801]], original[:offsets[4801]])
    resumed = original[offsets[4816]:]
    same("after major sync", padded[-len(resumed):], resumed)
    decoded = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-f", "truehd", "-i", "-",
                              "-f", "s32le", "-"], input=padded, stdout=subprocess.PIPE, check=True).stdout
    if len(decoded) != 16 * 48000 * 8 or any(decoded[4801 * 320:4816 * 320]):
        raise AssertionError("expected silence up to the next independent TrueHD unit")
    print("    TrueHD repair opt-out, alternate mismatch, silence and byte-exact recovery")
    for num, source in [(3, plain), (4, pair)]:
        data = bytearray(source.read_bytes())
        pos = next(items(data)) + 14
        start = struct.unpack_from(">I", data, pos)[0]
        cut = source.with_name("00001.mpls")
        for sec in range(1, 6):
            struct.pack_into(">II", data, pos, start + sec * 45000, start + (sec + 4) * 45000)
            cut.write_bytes(data)
            expected = original[offsets[sec * 1200]:offsets[(sec + 4) * 1200]]
            for mode, line in enumerate((LOSSLESS, DROP)):
                name = f"cut{num}-{sec}-{mode}"
                same(name, demux(name, cut, VIDEO, line)[".thd"], expected)
        print(f"0{num}  TrueHD ranges in {source.parents[2].name}")

    playlist = author("dts", 'A_DTS, "a.dts"', "--split-duration=1s")
    data = bytearray(playlist.read_bytes())
    starts = list(items(data))
    if len(starts) != 16:
        raise AssertionError("expected sixteen one-second clips")
    for condition in (6, 5):
        for start in starts[1:]:
            data[start + 12] = (data[start + 12] & 0xF0) | condition
        playlist.write_bytes(data)
        same(f"DTS cc={condition}", demux(f"dts{condition}", playlist, VIDEO, DTS)[".dts"],
             (root / "a.dts").read_bytes())
    # A real duplicate still has to be removed. Repeat the final DTS PES and
    # its timestamp just before the first one in the next clip.
    stream = playlist.parent.parent / "STREAM"
    first = (stream / "00000.m2ts").read_bytes()
    last = list(audio_packets(first))[-1][0]
    duplicate = b"".join(first[i:i + 192] for i in range(last, len(first), 192)
                         if struct.unpack_from(">H", first, i + 5)[0] & 8191 == 4352)
    path = stream / "00001.m2ts"
    second_clip = path.read_bytes()
    at = next(audio_packets(second_clip))[0]
    path.write_bytes(second_clip[:at] + duplicate + second_clip[at:])
    same("overlap", demux("overlap", playlist, DTS)[".dts"], (root / "a.dts").read_bytes())
    print("05  Seamless DTS joins with and without a repeated frame")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("Usage: python scripts/check_bluray_demux.py path/to/tsmuxer")
    binary = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="tsmuxer-demux-") as folder:
        generate(Path(folder))
        check(Path(folder), binary)
