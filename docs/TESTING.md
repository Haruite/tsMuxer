# tsMuxer : Testing

<!-- Modified in this fork for Blu-ray track extraction. -->
## Blu-ray demux regression checks

Run `python scripts/check_bluray_demux.py path/to/tsmuxer` from the repository root.
The script needs Python 3.8 or later, the `x264` command and FFmpeg with the `ac3`, `truehd`
and `dca` encoders on PATH. It creates temporary discs from generated media and compares
the extracted bytes with the source tracks. It checks changes on selected and unselected
PIDs, damaged AC-3 companions, TrueHD cuts with and without a companion, and seamless DTS joins.
It also damages a TrueHD length field, removes 100 ms before a clip boundary, and checks the
repaired audio against the original. A mismatched alternate must be rejected, the missing samples
must decode as silence, and a matching alternate must restore the original bytes.

For the playlist interface run `python scripts/check_playlist_demux.py path/to/tsmuxer`.
It also needs FFprobe. The checks cover range selection and shared reads, PID switches,
shared and missing slots, source and track failures, native TextST blocks, a PlayItem
boundary inside a GOP, chapter rounding at IDRs and open GOPs, and 24-bit LPCM
round-tripping through Wave64. The same test
compares standalone M2TS results with and without CLPI, checks a PMT conflict, and
verifies that retry ranges include missing PlayItems after a timestamp gap.

Run `python scripts/check_audio_repair.py path/to/tsmuxer` with the same tools and
the FFmpeg E-AC-3 encoder. The script checks AC-3, E-AC-3, DTS, 24-bit LPCM and
the AC-3 companion of TrueHD. It removes whole frames and partial PES payloads,
damages Dolby frame headers, and compares the PID and STN extraction paths.
It checks overlapping ranges, helper failure, the per-track opt-out, strict
decoding, PCM sample boundaries, rejecting a mismatched fragment and restoring
a matching copy byte for byte.

For DTS-HD MA and 7.1 Dolby Digital Plus, use a disc with the corresponding
streams. Check the reported frame counts and decode the entire file with
`ffmpeg -v error -xerror -err_detect explode -i <track> -f null -`. Check
the retained profile and channel count with FFprobe. Include a splice where
an XLL frame straddles two extension packets.

### Single-clip Blu-ray checks

Run `python scripts/check_bdmv_clip.py path/to/tsmuxer` with the same
tools. It generates test streams and checks output PID reservations,
retained audio PIDs, a byte-identical clone, remapping, SUP and audio
insertion, a multi-packet PMT and a synthetic interactive graphics PES
round trip. It checks IG PID assignment from an .mnu file and compares the
scan byte counts with the actual M2TS and CLPI sizes. It compares every retained transport packet with the source
including ATS. Negative tests cover collisions, unsafe overwrites, bandwidth,
queue limits, alignment, timing, CRCs, stream types, entry point addresses
and an absent TrueHD companion. Existing output must survive failed writes.

For a real disc, run the deep check on a copy of the M2TS and matching
CLPI. Add a clip-relative SUP, then compare the original and final hashes,
timestamps, entry point counts and reported warnings. Include a clip with
two video indexes when testing UHD. Test interactive menu navigation in a
player with the original authoring structures and the revised playlist.

## Manual checks

The following checks use a short file of your own. A minute or two of H.264 or HEVC video
with AC-3 sound is enough.

## The programs start

`tsMuxeR` with no arguments prints its version on the first line, such as `tsMuxeR version 4.1.0 (git-1234abc)`.
`tsMuxeR source.mkv` lists the tracks of a file: the Stream ID and the Track ID of each are what its line in a meta
file needs.

## A mux

Write a meta file, `test.meta`, from the listing:

```
MUXOPT --no-pcr-on-video-pid --new-audio-pes --vbr --vbv-len=500
V_MPEG4/ISO/AVC, "source.mkv", track=1
A_AC3, "source.mkv", track=2
```

(`V_MPEGH/ISO/HEVC` for HEVC video.) A file named without its folder is looked for in the current folder, so run
the commands from the folder that holds it. Then mux it to each kind of output:

```
tsMuxeR test.meta out.m2ts
tsMuxeR test.meta out.mkv
```

and, with `--blu-ray` added to the MUXOPT line, to a Blu-ray folder and an image:

```
tsMuxeR test.meta out_folder
tsMuxeR test.meta out.iso
```

Each ends with `Mux successful complete` and exit code 0. Then check that:

1. each output plays, and seeking works in it
2. `tsMuxeR out.m2ts` (or `out.mkv`, or the `.m2ts` in `out_folder/BDMV/STREAM`) lists the same tracks as the source
3. the log has no warning that you do not expect

## Two builds compared

The same meta file and source give the same output byte for byte, run after run, for a TS, an M2TS and a Blu-ray
folder, so two builds can be compared with a checksum of each file. An ISO image is the same when `--constant-iso-hdr`
is on the MUXOPT line. A Matroska file is not: its unique IDs are new on every run, so two Matroska files differ in
a few bytes even from the same build.

## The window

Start `tsMuxerGUI`, add the file, choose an output and press Start muxing. The meta file box shows what is muxed;
Save meta file writes it, and the command line gives the same output from it.

## If something fails

Please report it with the bug report form on GitHub, with the version line and the full log, the meta file, what
you expected and what happened instead. A short sample of the source helps most.
