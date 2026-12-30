<h1 align="center">SuperMotion</h1>

<br />

<div align="center">
    <img src="./src/img/logo.svg" alt="SuperMotion" height="100">
</div>

<br />

<p align="center">
    Enhance, resize and stabilize local videos on Apple silicon.
    <br />
    <br />
    <br />
    <img height="32" src="https://img.shields.io/badge/C%2B%2B-00599C?style=for-the-badge&amp;logo=cplusplus&amp;logoColor=white" alt="C++" />
</p>

<br />

<p align="center">
    <a href="#1-what-is-supermotion">What is SuperMotion?</a> ·
    <a href="#2-requirements">Requirements</a> ·
    <a href="#3-installation">Installation</a> ·
    <a href="#4-usage">Usage</a> ·
    <a href="#5-building-the-binary">Building the Binary</a>
</p>

<br />

## 1. What is SuperMotion?

SuperMotion restores detail and interpolates frames locally. It writes a new MP4, MOV or MKV file and leaves the source intact.

---

## 2. Requirements

### 2.1 Running SuperMotion

- Apple silicon Mac with macOS 15 or later and a valid license for this Mac
- About 3.8 GB for the executable and another 3.8 GB for its extracted cache

### 2.2 Building from source

- Xcode Command Line Tools and Python 3.12 with pip and venv
- Git LFS and a local license

---

## 3. Installation

Run `git lfs pull`, place your own `license.lic` and model definitions (`prob-4`, `pnat-1`, `iris-2`, `amq-13`, `ganim-1`, `apo-8`, `apf-2`, `cpe-2`, `ref-2`, `prap-3`, each ending in `.json`) in `~/Library/Application Support/cli-supermotion/models/` and run `./build.sh`. Keep `dist/supermotion` private because it contains an extractable copy of your license.

```bash
chmod +x ./dist/supermotion
./dist/supermotion --help
```

---

## 4. Usage

### 4.1 Commands

Build a private executable.

```bash
./build.sh
```

Supply local paths with `--input` and `--output`, followed by all video options. Use `--overwrite-output true` to replace an existing video after a successful render or `false` to require a new destination. Use `auto` for both dimensions to keep the source size and `source` to keep the frame rate. Run `./dist/supermotion --version true` to print the version or `./dist/supermotion --self-test true` to verify the models and license.

```bash
./dist/supermotion
```

Show usage and exit.

```bash
./dist/supermotion --help
```

Print the contract as JSON.

```bash
./dist/supermotion --describe
```

Print the version and exit.

```bash
./dist/supermotion --version true
```

<details>
<summary><strong>version parameters</strong></summary>

- `--version` (boolean) — Print the version and exit.

</details>

Verify the models and license.

```bash
./dist/supermotion --self-test true
```

<details>
<summary><strong>self-test parameters</strong></summary>

- `--self-test` (boolean) — Verify the models and license.

</details>

Start the SuperMotion MCP tools over stdio.

Use `supermotion` with the video options as JSON. Pass `width`, `height` and `fps` as strings and set `overwrite-output` explicitly. The `supermotion_version` and `supermotion_self_test` tools take no arguments.

Each request fits on one line of up to 64 KiB. Each instance handles one call at a time and returns `busy` for overlapping calls. Cancel a running call through your MCP client.

```bash
./dist/supermotion --mcp
```

### 4.2 Parameters

<details>
<summary><strong>Parameters</strong></summary>

- `--input` (file-path) — Path to the source video.
- `--output` (file-path) — Destination MP4, MOV or MKV path.
- `--overwrite-output` (boolean) — Allow replacing an existing regular output file. The input cannot be replaced.
- `--model` (string) — Choose an enhancement model or none to skip enhancement.
- `--width` (string) — Use auto or a width from 1 to 100000 pixels.
- `--height` (string) — Use auto or a height from 1 to 100000 pixels.
- `--fps` (string) — Use source or a rate from 1 to 240 including fractions such as 60000/1001.
- `--stabilize` (boolean) — Reduce camera shake.
- `--noise` (number) — Set noise strength.
- `--grain` (number) — Set grain strength.

</details>

### 4.3 Examples

<details>
<summary><strong>Interpolate a video to 60 frames per second</strong></summary>

```bash
./dist/supermotion \
    --input input.mp4 \
    --output smooth.mp4 \
    --overwrite-output false \
    --model none \
    --width auto \
    --height auto \
    --fps 60 \
    --stabilize false \
    --noise 0 \
    --grain 0
```

</details>

---

## 5. Building the Binary

Build a private executable.

```bash
./build.sh
```

---

[Back to top ↑](#1-what-is-supermotion)
