"""Build the private universal executable. Only build time uses the source tree."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import tempfile
import nlohmann_json
from generate_contract import generate


ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "src"
LICENSE = Path.home() / "Library/Application Support/cli-supermotion/models/license.lic"
RUNTIME = SRC / "runtimes/topaz"
BUILD = Path.home() / "Library/Caches/cli-supermotion-build"
OUTPUT = ROOT / "dist/supermotion"
MAX_BYTES = (1 << 32) - 1
MODELS = SRC / "models/topaz"
MODEL_FILES = {"prob-4": 16, "pnat-1": 4, "iris-2": 16, "amq-13": 24, "ganim-1": 4,
               "apo-8": 4, "apf-2": 4, "cpe-2": 1, "ref-2": 1, "prap-3": 1}


def model_inputs(folder, model):
    """Generate the packaged definition and weights from the same tile list."""
    path = LICENSE.parent / (model + ".json")
    if path.is_symlink() or not path.is_file():
        raise SystemExit(f"Missing or linked definition: {path}")
    data = json.loads(path.read_text())
    if model != f"{data['shortName']}-{data['version']}" or not data["enabled"]:
        raise SystemExit(f"Invalid model definition: {path}")
    weights = set()
    for scale, net in data["backends"]["coreml"]["scales"].items():
        if "spec" in net:
            # Current Apple silicon versions. The 4x networks use the base spec.
            spec = "15" if model in ("pnat-1", "ganim-1") else "0" if scale == "4" else "13"
            net["spec"] = {spec: net["spec"][spec]}
            net = net["spec"][spec]

        tiles = [(None, None)]  # Shared estimator
        if "blocks" in net:
            last = (384, 576) if (model, scale) == ("iris-2", "1") else (672, 384)
            tiles = [(288, 288), (480, 384), (384, 480), last]
            if model in ("ref-2", "cpe-2"):
                tiles = [last]
            blocks = net["blocks"]
            if not set(tiles).issubset(zip(blocks[::2], blocks[1::2])):
                raise SystemExit(f"Unsupported tile for {model}, {scale}x")
            net["blocks"] = [n for pair in tiles for n in pair]
        for width, height in tiles:
            for pattern in net["nets"]:
                filename = pattern.replace("[W]", str(width)).replace("[H]", str(height)).replace("[S]", scale)
                if not re.fullmatch(r"[A-Za-z0-9-]+\.tz", filename):
                    raise SystemExit(f"Invalid weight name: {filename}")
                weights.add(model.replace("-", "-v") + "-" + filename + "3")
    if len(weights) != MODEL_FILES[model]:
        raise SystemExit(f"Unexpected number of weights for {model}")
    definition = folder / path.name
    definition.write_text(json.dumps(data, indent=4) + "\n")
    yield "models/" + path.name, definition
    for name in sorted(weights):
        matches = [p / name for p in (MODELS, MODELS / "variants") if (p / name).exists()]
        if len(matches) != 1:
            raise SystemExit(f"Missing or duplicated model weight: {name}")
        yield "models/" + name, matches[0]


def inputs(folder):
    for path in (RUNTIME, RUNTIME / "bin", RUNTIME / "Frameworks", MODELS, MODELS / "variants"):
        if path.is_symlink() or not path.is_dir():
            raise SystemExit(f"Missing or linked resource directory: {path}")
    yield "models/license.lic", LICENSE
    yield "models/tvai.tz", MODELS / "tvai.tz"
    for name in ("ffmpeg", "ffprobe"):
        yield "runtime/bin/" + name, RUNTIME / "bin" / name
    for path in sorted((RUNTIME / "Frameworks").iterdir()):
        if path.suffix in (".dylib", ".so"):
            yield "runtime/Frameworks/" + path.name, path
    for model in MODEL_FILES:
        yield from model_inputs(folder, model)
    yield "NOTICE.txt", SRC / "tools/NOTICE.txt"


def collect(folder):
    entries = []
    with (folder / "assets").open("xb") as out:
        for name, path in inputs(folder):
            if path.is_symlink() or not path.is_file() or not path.stat().st_size:
                raise SystemExit(f"Missing, empty or linked resource: {path}")
            if path.stat().st_size < 1024 and path != LICENSE and path.read_bytes().startswith(b"version https://git-lfs.github.com/spec/"):
                raise SystemExit("Run git lfs pull before building SuperMotion.")
            offset = out.tell()
            digest = hashlib.sha256()
            with path.open("rb") as source:
                for block in iter(lambda: source.read(4 * 1024 * 1024), b""):
                    digest.update(block)
                    out.write(block)
            length = out.tell() - offset
            mode = "0700" if name.startswith("runtime/bin/") else "0600"
            entries.append(f'    {{{json.dumps(name)}, {offset}, {length}, {mode}, "{digest.hexdigest()}"}},')
        size = out.tell()
    if size > MAX_BYTES:
        raise SystemExit(f"Resources alone exceed 4,294,967,295 bytes ({size:,} bytes)")
    print(f"Packed {sum(MODEL_FILES.values())} weights, {size:,} resource bytes total.", flush=True)
    manifest = "\n".join(entries)
    identifier = hashlib.sha256(manifest.encode()).hexdigest()
    (folder / "assets.inc").write_text(
        f'static constexpr char bundleID[] = "{identifier}";\n'
        f'static constexpr size_t payloadSize = {size};\n'
        'static constexpr Asset resources[] = {\n' + manifest + '\n};\n'
    )


def build():
    BUILD.mkdir(exist_ok=True)
    OUTPUT.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        folder = Path(tmp)
        generate(folder)
        collect(folder)
        flags = ["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Wpedantic",
                 "-mmacosx-version-min=15.0", "-fblocks", "-I", ".", "-I", SRC / "core", "-isystem", nlohmann_json.get_include(), "-lobjc", SRC / "main.mm",
                 SRC / "core/bundle.cpp"]
        # A 3.8 GB arm64 image overlaps the macOS shared cache. Embed the
        # read-only payload once in the x86_64 slice and read it on either CPU.
        subprocess.run([*flags, "-arch", "arm64", "-o", "arm64"], cwd=folder, check=True)
        subprocess.run([*flags, "-arch", "x86_64", "-Wl,-sectcreate,__SUPERMOTION,__assets,assets",
                        "-Wl,-segprot,__SUPERMOTION,r,r", "-o", "x86_64"], cwd=folder, check=True)
        (folder / "assets").unlink()
        binary = folder / OUTPUT.name
        subprocess.run(["lipo", "-create", "arm64", "x86_64", "-output", binary], cwd=folder, check=True)
        (folder / "x86_64").unlink()
        binary.chmod(0o700)
        subprocess.run(["codesign", "--force", "--sign", "-", "--timestamp=none", binary], check=True)
        if binary.stat().st_size > MAX_BYTES:
            raise SystemExit(f"Signed executable exceeds 4,294,967,295 bytes ({binary.stat().st_size:,} bytes)")
        subprocess.run(["codesign", "--verify", "--strict", "--all-architectures", binary], check=True)
        # Smoke-test only the binary, with a clean, isolated home, before publishing.
        home = folder / "home"
        home.mkdir(mode=0o700)
        env = {"HOME": str(home), "PATH": "/usr/bin:/bin"}
        # A single local frame exercises extraction and encoding without a GPU or activation.
        (home / "frame.ppm").write_bytes(b"P6\n64 64\n255\n" + bytes(64 * 64 * 3))
        subprocess.run([binary, "--input", "frame.ppm", "--output", "frame.mov", "--overwrite-output", "false",
                        "--model", "none", "--width", "auto",
                        "--height", "auto", "--fps", "source", "--stabilize", "false",
                        "--noise", "0", "--grain", "0"], cwd=home, env=env,
                       stdout=subprocess.DEVNULL, check=True)
        binary.replace(OUTPUT)
    print(f"{OUTPUT} ({OUTPUT.stat().st_size:,} bytes)")


if __name__ == "__main__":
    os.umask(0o077)
    build()
