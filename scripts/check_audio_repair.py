#!/usr/bin/env python3
# Apache License 2.0, see LICENSE and NOTICE.
"""Check Blu-ray audio repair without redistributing material from a disc."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from check_bluray_demux import audio_packets, generate


def require(ok, description):
    if not ok:
        raise AssertionError(description)


def remove_audio(data, start, stop):
    """Leave other PIDs, byte addresses, and CLPI indexes untouched."""
    for i in range(start, stop, 192):
        if (data[i + 5] & 31) * 256 + data[i + 6] == 4352:
            data[i + 5:i + 7] = b"\x1f\xff"


def check(root, exe):
    def run(opts, line, dest):
        meta = root / "job.meta"
        meta.write_text(f"MUXOPT {opts}\n{line}\n", encoding="utf-8")
        result = subprocess.run([exe, meta, dest], cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=60, encoding="utf-8", errors="replace")
        if result.returncode:
            raise RuntimeError(result.stdout)
        return result.stdout

    def extract(name, source, codec, native=True, options="", params=""):
        dest = root / name
        dest.mkdir()
        track = "stn=audio:1" if native and source.suffix == ".mpls" else "track=4352"
        flag = "--demux-result=result.json" if native else "--playlist-clips=played"
        run(f"--demux --no-chapters {flag} {options}", f'{codec}, "{source}", {track}{params}', dest)
        if not native:
            return next(dest.iterdir()).read_bytes()
        doc = json.loads((dest / "result.json").read_text(encoding="utf-8"))
        return [r["tracks"][0]["parts"] for r in doc["ranges"]]

    def payload(part):
        return Path(part["path"]).read_bytes()

    def decoded(part):
        return subprocess.check_output(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                                        "-i", part["path"], "-f", "s32le", "-"], timeout=30)

    generate(root)
    for name, options in [("plus.ec3", "-c:a eac3 -b:a 640k -f eac3"), ("tone.wav", "-c:a pcm_s24le")]:
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i",
                        "sine=frequency=440:sample_rate=48000:duration=16", "-ac", "2",
                        *options.split(), name], check=True, cwd=root)

    for label, codec, source, length, samples in [
        ("ac3", "A_AC3", "core.ac3", 1536, 1536),
        ("eac3", "A_AC3", "plus.ec3", 2560, 1536),
        ("dts", "A_DTS", "a.dts", 1024, 512),
        ("pcm", "A_LPCM", "tone.wav", 1440, 240),
    ]:
        run("--blu-ray --start-time=00:00:30.000",
            f'V_MPEG4/ISO/AVC, "v.264", fps=24\n{codec}, "{source}"', root / label)
        disc = root / label / "BDMV"
        playlist = disc / "PLAYLIST/00000.mpls"
        path = disc / "STREAM/00000.m2ts"
        original = path.read_bytes()
        starts = list(audio_packets(original))
        good = extract(f"{label}-good", playlist, codec)[0][0]
        ref = payload(good)
        if label != "pcm":
            require(ref == (root / source).read_bytes(), f"{label} intact input")
        header = len(ref) - length * len(starts)
        require(header >= 0 and good["frames"] == len(starts) and not good["paddedUnits"], f"{label} frame count")
        lo, hi = header + 30 * length, header + 33 * length

        # OUT_time alone does not establish missing frames after a clean ending.
        early = bytearray(original)
        remove_audio(early, starts[-50][0], len(early))
        path.write_bytes(early)
        ending = extract(f"{label}-early", playlist, codec)[0][0]
        require(ending["frames"] == len(starts) - 50 and not ending["paddedUnits"] and not ending["unfilledUnits"]
                and ending["end"] + ending["earlyEndTicks"] == good["end"], f"{label} early end")
        if label != "pcm":
            require(payload(ending) == ref[:-50 * length] == extract(f"{label}-end-pid", playlist, codec, False),
                    f"{label} kept original ending")
        fragment = bytearray(original)
        remove_audio(fragment, starts[-50][0] + 192, len(fragment))
        path.write_bytes(fragment)
        ended = extract(f"{label}-fragment", playlist, codec)[0][0]
        require(ended["paddedUnits"] == 1 and ended["frames"] == len(starts) - 49 and
                ended["earlyEndTicks"] > 0, f"{label} only replace the observed fragment")

        # Lose three whole frames. Keep every original byte on both sides of the hole.
        broken = bytearray(original)
        remove_audio(broken, starts[30][0], starts[33][0])
        path.write_bytes(broken)
        result = extract(f"{label}-pad", playlist, codec)[0][0]
        data = payload(result)
        raw = extract(f"{label}-standalone", path, codec, options="--check-pmt")[0][0]
        require(payload(raw) == data and raw["paddedUnits"] == 3 and raw["samples"] == good["samples"],
                f"{label} standalone repair report")
        require(result["paddedUnits"] == 3 and not result["unfilledUnits"] and result["status"] == "success",
                f"{label} padding")
        event, = result["audioEvents"]
        require(event["action"] == "padded" and event["units"] == 3 and event["start"] == 30 * samples * 90000 // 48000,
                f"{label} internal gap location")
        require(len(data) == len(ref) and data[:lo] == ref[:lo] and data[hi:] == ref[hi:], f"{label} splice")
        require(len(decoded(result)) == len(starts) * samples * 2 * 4, f"{label} decoded length")
        require(data == extract(f"{label}-pid", playlist, codec, False), f"{label} PID extraction")
        require(data == extract(f"{label}-m2ts", path, codec, False), f"{label} M2TS extraction")
        if label == "pcm":
            require(not any(data[lo:hi]), "nonzero PCM padding")
        if label == "ac3":
            off = extract("optout", playlist, codec, params=", no-audio-repair")[0]
            require(len(off) == 2 and b"".join(map(payload, off)) == ref[:lo] + ref[hi:], "opt-out")
            noff = extract("unavailable", playlist, codec, options="--ffmpeg=does-not-exist-ffmpeg")[0]
            require(len(noff) == 2 and sum(p["unfilledUnits"] for p in noff) == 3, "missing helper")
            ranges = extract("ranges", playlist, codec, options="--playlist-ranges=0:180000,0:360000,360000:720000")
            require([a[0]["paddedUnits"] for a in ranges] == [3, 3, 0], "independent ranges")
            require(payload(ranges[1][0]).startswith(payload(ranges[0][0])), "overlapping ranges")

        if label in ("ac3", "eac3"):
            damaged = bytearray(original)
            damaged[starts[15][1] + (4 if label == "ac3" else 3)] ^= 2
            damaged[starts[24][1]] ^= 1
            path.write_bytes(damaged)
            fixed = extract(f"{label}-header", playlist, codec)[0][0]
            require(fixed["repairedUnits"] == 2 and payload(fixed) == ref, f"{label} verified header repair")

        lead = bytearray(original)
        remove_audio(lead, starts[0][0] + 192, starts[1][0])
        path.write_bytes(lead)
        first = extract(f"{label}-first", playlist, codec)[0][0]
        require(first["paddedUnits"] == 1 and first["firstPts"] == good["firstPts"] and
                payload(first)[header + length:] == ref[header + length:], f"{label} truncated start")

        # A short PES followed by intact frames must never consume the next sync word.
        short = bytearray(original)
        remove_audio(short, starts[30][0] + 192, starts[31][0])
        path.write_bytes(short)
        one = extract(f"{label}-short", playlist, codec)[0][0]
        repaired = payload(one)
        require(one["paddedUnits"] == 1 and one["damage"] and repaired[:lo] == ref[:lo] and
                repaired[lo + length:] == ref[lo + length:], f"{label} short frame")
        if label == "pcm":
            keep = (starts[30][0] + 192 - starts[30][1] - 4) // 6 * 6
            require(repaired[lo:lo + keep] == ref[lo:lo + keep] and not any(repaired[lo + keep:lo + length]),
                    "complete LPCM sample groups")
        require(repaired == extract(f"{label}-short-pid", playlist, codec, False), f"{label} PID short frame")

        # Identical candidate clock and anchors, with a different retained prefix.
        copy = path.with_name("00099.m2ts")
        shutil.copyfile(disc / "CLIPINF/00000.clpi", disc / "CLIPINF/00099.clpi")
        wrong = bytearray(original)
        wrong[starts[30][1] + 30] ^= 1
        copy.write_bytes(wrong)
        rejected = extract(f"{label}-wrong", playlist, codec)[0][0]
        require(not rejected["recoveredUnits"] and rejected["paddedUnits"] == 1, f"{label} mismatched copy")
        copy.write_bytes(original)
        restored = extract(f"{label}-restore", playlist, codec, options="--ffmpeg=does-not-exist-ffmpeg")[0][0]
        require(restored["recoveredUnits"] == 1 and payload(restored) == ref, f"{label} original recovery")
        print(f"{label}  intact, missing frames, truncated PES, silence, mismatch and exact recovery")

    run("--blu-ray --start-time=00:00:30.000",
        'V_MPEG4/ISO/AVC, "v.264", fps=24\nA_MLP, "a.thd", merge-ac3-file="core.ac3"', root / "pair")
    pair = root / "pair/BDMV"
    stream = pair / "STREAM/00000.m2ts"
    data = bytearray(stream.read_bytes())
    packets = list(audio_packets(data))
    index = next(i for i, (_, pos) in enumerate(packets) if i > 302 and data[pos - 1] == 0x76)
    remove_audio(data, packets[index][0], packets[index + 1][0])
    stream.write_bytes(data)
    playlist = pair / "PLAYLIST/00000.mpls"
    line = ", down-to-ac3"
    core = extract("companion", playlist, "A_AC3", params=line)[0][0]
    require(core["paddedUnits"] == 1 and len(payload(core)) == (root / "core.ac3").stat().st_size and
            payload(core) == extract("companion-pid", playlist, "A_AC3", False, params=line), "AC-3 companion")
    require(payload(extract("lossless", playlist, "A_MLP")[0][0]) == (root / "a.thd").read_bytes(),
            "AC-3 repair changed lossless extraction")
    remove_audio(data, packets[-500][0], len(data))
    stream.write_bytes(data)
    ending = extract("lossless-end", playlist, "A_MLP")[0][0]
    require(ending["earlyEndTicks"] > 0 and not ending["paddedUnits"] and
            payload(ending) == extract("lossless-end-legacy", stream, "A_MLP", False, params=", drop-ac3-core"),
            "TrueHD clean early end")
    print("TrueHD  AC-3 companion repair and intact lossless stream")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="tsmuxer-audio-") as folder:
        check(Path(folder), Path(sys.argv[1]).resolve())
