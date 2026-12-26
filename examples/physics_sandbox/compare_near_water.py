"""The ways the water playground shows the water around the player, side by side: pictures and what each costs on this machine.

Plays the same short scenes (gfx_water_playground --shot) once per way and round, one after another, then writes to --output:
a picture of each (PNG), one of its triangles and one of them all from high up (unless --no-mesh), the program's own output of each run,
and comparison.md: per scene, the water's GPU time a step, the drawing's GPU time a frame, their sum, and the drawing's passes, as
medians of the rounds' medians.

    python examples/physics_sandbox/compare_near_water.py [--build] [--program <gfx_water_playground>] [--output near_water_comparison]
        [--ways uniform,off,shading,visual,simulated-1,simulated-2,both-1] [--shots wade,swim,splash,shore,river] [--rounds 3]
        [--size 1920x1080] [--frames <count>] [--device <index>] [--no-mesh]

--build builds the profile preset's playground first (its CMake and compilers are those of the preset). The ways:
    uniform      as it was: the look the playground had, the simulation's cells of 25 cm wherever something happens, however far
    off          that look, the simulation's cells growing with the distance to the player (as in every way below)
    shading      the same mesh in the near water's look: what the look alone gives and costs
    visual       approach A: a finely tessellated window with ripples of its own, the simulation unchanged
    simulated-N  approach B: the cells around the player halved N times, the window drawn without ripples of its own
    both-N       approach B with the ripples of approach A on top

Keep the machine otherwise idle, unlocked and plugged in: a locked screen paces what is presented. Only the Python standard library.
"""
import argparse
import dataclasses
import pathlib
import re
import statistics
import struct
import subprocess
import sys
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
OVERVIEW = "overview"  # the shot from high up
WATER = re.compile(r"^GPU: water ([0-9.]+) ms a step \(95 %: ([0-9.]+)\), whole steps ([0-9.]+) ms")
DRAWN = re.compile(r"drawn in ([0-9.]+) ms of GPU \(95 %: ([0-9.]+)\)")
TILES = re.compile(r"^water: .* in ([0-9]+) tiles \(([0-9]+) at most, ([0-9]+) finest now.* ([0-9]+) updates a substep at most, ([0-9]+) replays; ([+-][0-9.]+) l")
CELLS = re.compile(r"^\s+([0-9.]+) million cells updated a step")
PASS = re.compile(r"^    (\S.*?)\s+([0-9.]+) ms \(95 %: ([0-9.]+)\)$")


@dataclasses.dataclass
class Run:
    """What one run printed."""
    device: str
    water: float
    step: float
    drawn: float
    tiles: int
    updates: int
    replays: int
    cells: float
    passes: dict[str, float]


def arguments_of(way: str) -> list[str]:
    """The playground's options of a way."""
    if way == "uniform":
        return ["--near", "off", "--finest-radius", "0"]
    if way in ("off", "shading", "visual"):
        return ["--near", way]
    match = re.fullmatch(r"(simulated|both)-([1-3])", way)
    if match is None:
        raise SystemExit(f"no way is named {way!r}: uniform, off, shading, visual, simulated-1..3 or both-1..3")
    return ["--near", "simulated", "--refined", match.group(2), "--ripples", "on" if match.group(1) == "both" else "off"]


def write_png(picture: pathlib.Path, target: pathlib.Path) -> None:
    """Writes a binary PPM as a PNG."""
    data = picture.read_bytes()
    header = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    if header is None:
        raise SystemExit(f"{picture} is no binary PPM")
    width, height = int(header.group(1)), int(header.group(2))
    texels = memoryview(data)[header.end():]
    rows = b"".join(b"\0" + bytes(texels[3 * width * row:3 * width * (row + 1)]) for row in range(height))

    def chunk(kind: bytes, content: bytes) -> bytes:
        return struct.pack(">I", len(content)) + kind + content + struct.pack(">I", zlib.crc32(kind + content))

    target.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                       chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))


def figures_of(output: str) -> Run:
    """The figures in a run's output."""
    device = re.search(r"window on '(.*)': (\S+) pixels", output)
    water = next(filter(None, map(WATER.search, output.splitlines())), None)
    drawn = DRAWN.search(output)
    tiles = next(filter(None, map(TILES.search, output.splitlines())), None)
    cells = next(filter(None, map(CELLS.search, output.splitlines())), None)
    if None in (device, water, drawn, tiles, cells):
        raise ValueError("the output lacks the figures compared")
    passes = {match.group(1): float(match.group(2)) for match in map(PASS.match, output.splitlines()) if match}
    return Run(device=f"{device.group(1)}, {device.group(2)} pixels", water=float(water.group(1)), step=float(water.group(3)), drawn=float(drawn.group(1)),
               tiles=int(tiles.group(2)), updates=int(tiles.group(4)), replays=int(tiles.group(5)), cells=float(cells.group(1)), passes=passes)


def report(runs: dict[tuple[str, str], list[Run]], shots: list[str], ways: list[str], options: argparse.Namespace) -> str:
    """comparison.md."""
    median = statistics.median
    device = next(iter(runs.values()))[0].device
    lines = ["# The water around the player: the ways compared", "", f"{device}; medians of {options.rounds} rounds (each run's own figures are medians too).",
             "", "One step of 1/60 s a frame: *together* is what the GPU does for the water's simulation and for drawing the whole scene in a frame.", ""]
    for shot in shots:
        lines += [f"## {shot}", "", f"| | water, ms a step | drawing, ms a frame | together, ms | against `{ways[0]}` | tiles | updates a substep | million cells updated a step |", "|---|---|---|---|---|---|---|---|"]
        base = None
        for way in ways:
            of_way = runs.get((shot, way))
            if not of_way:
                lines.append(f"| {way} | failed | | | | | | |")
                continue
            water, drawn = median(run.water for run in of_way), median(run.drawn for run in of_way)
            base = water + drawn if way == ways[0] else base
            against = "" if base is None else f"{water + drawn - base:+.2f} ms"
            lines.append(f"| {way} | {water:.2f} | {drawn:.2f} | **{water + drawn:.2f}** | {against} | {max(run.tiles for run in of_way)} | "
                         f"{max(run.updates for run in of_way)} | {median(run.cells for run in of_way):.2f} |")
        measured = [way for way in ways if runs.get((shot, way))]
        names = list(dict.fromkeys(name for way in measured for run in runs[shot, way] for name in run.passes))
        if names:
            lines += ["", "| drawing's pass, ms | " + " | ".join(measured) + " |", "|---|" + "---|" * len(measured)]
            for name in names:
                values = [[run.passes[name] for run in runs[shot, way] if name in run.passes] for way in measured]
                lines.append(f"| {name} | " + " | ".join(f"{median(value):.3f}" if value else "" for value in values) + " |")
        for way in measured:
            lines += ["", f"{way}:", "", f"![{shot}, {way}]({shot}_{way}.png)"]
            if (options.output / f"{shot}_{way}_mesh.png").is_file():
                lines += ["", f"![{shot}, {way}, its triangles]({shot}_{way}_mesh.png)"]
        lines.append("")
    seen = [way for way in ways if (options.output / f"{OVERVIEW}_{way}_mesh.png").is_file()]
    if seen:
        lines += ["## The mesh from above", "", "Triangles of gray 2 m, violet 1 m, blue 50 cm, cyan 25 cm, green 12 cm, yellow 6 cm, red 3 cm.", ""]
        lines += [line for way in seen for line in (f"{way}:", "", f"![from above, {way}]({OVERVIEW}_{way}_mesh.png)", "")]
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Compares the ways the water playground shows the water around the player.")
    parser.add_argument("--build", action="store_true", help="configure and build the profile preset's playground first")
    parser.add_argument("--program", type=pathlib.Path, help="the playground (default: the profile build's)")
    parser.add_argument("--output", type=pathlib.Path, default=pathlib.Path("near_water_comparison"))
    parser.add_argument("--ways", default="uniform,off,shading,visual,simulated-1,simulated-2,both-1")
    parser.add_argument("--shots", default="wade,swim,splash,shore,river")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--size", default="1920x1080")
    parser.add_argument("--frames", type=int, help="frames of a run (default: as many as the shot takes)")
    parser.add_argument("--measure-after", type=int, default=40)
    parser.add_argument("--device", type=int, help="the physical device's index (default: the program's choice)")
    parser.add_argument("--no-mesh", action="store_true", help="no pictures of the triangles (a run more for each scene and way, not measured)")
    parser.add_argument("--timeout", type=float, default=600.0, help="seconds a run may take")
    options = parser.parse_args()
    if options.build:
        for command in (["cmake", "--preset", "profile"], ["cmake", "--build", "--preset", "profile", "--target", "gfx_water_playground"]):
            subprocess.run(command, cwd=ROOT, check=True)
    suffix = ".exe" if sys.platform == "win32" else ""
    program = (options.program or ROOT / "build" / "profile" / "examples" / "physics_sandbox" / f"gfx_water_playground{suffix}").resolve()
    if not program.is_file():
        raise SystemExit(f"{program} is not built: add --build, or name another with --program")
    ways, shots = options.ways.split(","), options.shots.split(",")
    commands = {way: arguments_of(way) for way in ways}
    options.output.mkdir(parents=True, exist_ok=True)

    runs: dict[tuple[str, str], list[Run]] = {}
    failures = 0
    for turn in range(options.rounds):
        for shot in shots:
            for way in ways if turn % 2 == 0 else reversed(ways):  # (so that what runs first is not always the same)
                name = f"{shot}_{way}"
                picture = (options.output / f"{name}.ppm").resolve()
                command = [str(program), "--shot", shot, *commands[way], "--measure-after", str(options.measure_after), "--size", options.size]
                command += ["--frames", str(options.frames)] if options.frames is not None else []
                command += ["--device", str(options.device)] if options.device is not None else []
                command += ["--capture", str(picture)] if turn == 0 else []
                try:
                    done = subprocess.run(command, cwd=options.output, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=options.timeout, check=False)
                    output, code = done.stdout + done.stderr, done.returncode
                except subprocess.TimeoutExpired:
                    output, code = "timed out", -1
                (options.output / f"{name}_{turn + 1}.txt").write_text(output, encoding="utf-8")
                try:
                    if code != 0:
                        raise ValueError(f"exit code {code}")
                    run = figures_of(output)
                except ValueError as problem:
                    failures += 1
                    print(f"{name}, round {turn + 1}: failed ({problem}); see {name}_{turn + 1}.txt", flush=True)
                    continue
                runs.setdefault((shot, way), []).append(run)
                if turn == 0:
                    write_png(picture, options.output / f"{name}.png")
                    picture.unlink()
                print(f"{name}, round {turn + 1}: water {run.water:.2f} ms a step, drawing {run.drawn:.2f} ms a frame", flush=True)
    if not runs:
        return 1

    # The triangles: the window's as the GPU cuts them, and for approach B the simulation's cells; then all of them from high up.
    for shot, way in [] if options.no_mesh else [*runs, *((OVERVIEW, way) for way in ways)]:
        picture = (options.output / f"{shot}_{way}_mesh.ppm").resolve()
        command = [str(program), "--shot", shot, *commands[way], "--mesh", "simulated" if way.startswith("simulated") and shot != OVERVIEW else "drawn", "--size", options.size, "--capture", str(picture)]
        command += ["--frames", str(options.frames)] if options.frames is not None and shot != OVERVIEW else ["--frames", "60"] if shot == OVERVIEW else []
        command += ["--device", str(options.device)] if options.device is not None else []
        try:
            subprocess.run(command, cwd=options.output, capture_output=True, timeout=options.timeout, check=True)
            write_png(picture, picture.with_suffix(".png"))
            picture.unlink()
            print(f"{shot}_{way}: its triangles", flush=True)
        except (subprocess.SubprocessError, OSError) as problem:
            failures += 1
            print(f"{shot}_{way}: no picture of its triangles ({problem})", flush=True)
    target = options.output / "comparison.md"
    target.write_text(report(runs, shots, ways, options), encoding="utf-8")
    print(f"written: {target.resolve()}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
