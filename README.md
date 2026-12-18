<br />
<div align="center">
    <img src="./src/images/logo.svg" alt="SuperMotion" height="100">
</div>

<h1 align="center">SuperMotion</h1>

<p align="center">
    A standalone command-line tool that upscales, smooths, and stabilizes videos locally on your Mac.
    <br />
    <br />
    <br />
    <a href="https://isocpp.org/">
        <img height="32" src="https://img.shields.io/badge/C%2B%2B-00599C?style=for-the-badge&logo=cplusplus&logoColor=white" alt="C++" />
    </a>
    <a href="https://ffmpeg.org/">
        <img height="32" src="https://img.shields.io/badge/FFmpeg-007808?style=for-the-badge&logo=ffmpeg&logoColor=white" alt="FFmpeg" />
    </a>
    <a href="https://developer.apple.com/documentation/coreml">
        <img height="32" src="https://img.shields.io/badge/Core_ML-111111?style=for-the-badge&logo=apple&logoColor=white" alt="Core ML" />
    </a>
    <a href="https://developer.apple.com/documentation/videotoolbox">
        <img height="32" src="https://img.shields.io/badge/VideoToolbox-111111?style=for-the-badge&logo=apple&logoColor=white" alt="VideoToolbox" />
    </a>
</p>

---

## Overview

SuperMotion runs offline as a single executable. You can copy it between supported Macs and run it from a terminal or script. It includes FFmpeg and FFprobe.

Use `--width` or `--height` to resize a video, `--fps` to change the frame rate and `--stabilize` to reduce camera shake. You can use these options separately or together.

### Supported formats

| Input or output | Format |
| --- | --- |
| Input | Local video files that the bundled FFmpeg can decode, including MP4, MOV, MKV and WebM |
| MP4 or MKV output | H.264 for SDR or 10-bit HEVC for HDR sources marked PQ or HLG |
| MOV output | Apple ProRes 422 HQ |

---

## Requirements

### Running SuperMotion

- A Mac with Apple silicon (`arm64`) running macOS 15 or later
- About 3.80 GB for the executable and 3.77 GB for the local cache, plus space for temporary files and the output video
- A valid license covering the Mac

### Building from source

To [build the binary](#building-the-binary), you also need Xcode Command Line Tools, Python 3 and the private build files listed in [tools/build.py](tools/build.py). These files stay out of Git.

---

## Download

If you already have `dist/supermotion`, copy it anywhere and skip to [Usage](#usage).

For a private build from [Releases](https://github.com/chrisquices/cli-supermotion/releases), download both `supermotion.zip.001` and `supermotion.zip.002` from the same release. Open Terminal in the folder containing both parts and run the following command.

```bash
cat supermotion.zip.001 supermotion.zip.002 | /usr/bin/tar -xf - && chmod 700 supermotion
```

You can now move or symlink `supermotion` and delete both ZIP parts. The executable is ad hoc signed and has no Apple notarization.

**Keep the executable, ZIP parts and cache private.** Anyone with the executable can extract the bundled license.

The first command that uses the engine extracts its files to `~/Library/Caches/supermotion/<bundle-id>/`. Subsequent runs verify the cache and restore missing or damaged files from the executable. No extra installation or network connection is required.

---

## Usage

Open a terminal in `dist/` or wherever you copied `supermotion`. Pass a local input file and a new output path. Quote paths containing spaces.

To convert a 16:9 video to 1080p at 60 fps, run

```bash
./supermotion input.mp4 output.mp4 --height 1080 --fps 60
```

For a 9:16 portrait video, use `--width 1080` to get 1080 × 1920.

```bash
./supermotion vertical.mp4 portrait.mp4 --width 1080 --fps 60
```

You can also change the frame rate or stabilize a recording without resizing it.

```bash
./supermotion input.mp4 smooth.mp4 --fps 60
./supermotion "old footage.mov" steady.mov --stabilize --grain 8
```

### Parameters

| Flag | Default | Accepted values |
| --- | --- | --- |
| `--width` | Automatic | A whole number from 1 to 100,000 pixels. |
| `--height` | Automatic | A whole number from 1 to 100,000 pixels. |
| `--fps` | Source frame rate | A rate from 1 to 240, such as `60`, `29.97` or `60000/1001`. |
| `--stabilize` | Off | Takes no value. Analyzes camera shake and corrects it before frame interpolation. |
| `--noise` | `0` | A number from 0 to 100. Adds noise before enhancement. |
| `--grain` | `0` | A number from 0 to 100. Adds Gaussian grain. |
| `--help`, `-h` | | Show usage and exit. |
| `--version` | | Show the version and exit. |

Set one dimension to keep the original aspect ratio. Set both to force an exact size, which can stretch the picture. Omit both to keep the source size.

MP4 and MKV require even dimensions. If the source has an odd width or height and you omit both dimensions, SuperMotion pads that dimension by one pixel. MOV accepts odd dimensions.

### Frame interpolation

When you increase the frame rate, SuperMotion generates intermediate frames to keep the playback speed the same. For example, `--fps 60` converts both 24 fps and 30 fps recordings to 60 fps. A lower rate drops frames. An unchanged rate skips interpolation.

### Commands

| Command | Behavior |
| --- | --- |
| `./supermotion --help` | Show all available options and examples. |
| `./supermotion self-test` | Check the license on this Mac and render sample frames to test enhancement, frame interpolation and stabilization. |

### Output

SuperMotion processes the first video stream and keeps all audio tracks. It copies compatible audio and converts unsupported tracks to AAC for MP4 or MOV. It omits subtitles and attachments.

A successful render prints the absolute output path to `stdout`. Progress and errors go to `stderr`. SuperMotion refuses to overwrite an existing file. If a required license check fails, SuperMotion stops without saving the video.

---

## Updating

Replace `supermotion` with a new build or [download both parts](#download) of the same private release. You can delete old cache folders while SuperMotion is idle.

---

## Building the Binary

With the private build files in place under `src/`, run this command from the project root.

```bash
python3 tools/build.py
```

The build bundles the runtime, license and [third-party notices](NOTICE.txt). It verifies the signature, checks the 4 GB size limit and tests extraction before replacing `dist/supermotion`. Keep both architecture slices together. The Apple silicon launcher reads the resources stored in the Intel slice.

Run `bash tools/archive.sh` to create both ZIP parts in `dist/`. The script verifies the reassembled executable against the original using SHA-256. It runs locally and uploads nothing.

The [release workflow](.github/workflows/release.yml) runs manually on `main` in a private repository. It requires a trusted, self-hosted Apple silicon Mac with the build tools, GitHub CLI, `jq` and the private build files under `~/Projects/cli-supermotion/src/`.

### Tests

After building, run `python3 tests/test_cli.py -v` to check the portable executable, cache recovery, option validation, output protection and a real offline render.

Run `./dist/supermotion self-test` to check rendering and license validation on the current Mac.

Run `python3 tests/test_release.py -v` with `jq` installed to test the two-part release process and rollback locally without GitHub credentials.
