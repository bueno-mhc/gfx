"""Line coverage of a library's sources from a coverage build (the `coverage` preset: Debug with --coverage), with the
standard library only: gcov's JSON output read per object file, lines executed per source file summed, printed as a Markdown
table (and written to --output). Run the tests first (they write the .gcda files next to the objects).

    python tools/coverage_summary.py [--build build/coverage] [--sources source/animation] [--output report.md]
                                     [--gcov C:/msys64/ucrt64/bin/gcov.exe]
"""
import argparse
import json
import pathlib
import subprocess
import sys


def gcov_json(gcov, data_file):
    """gcov's JSON for one .gcda file (its object directory next to it), or None when gcov refuses it."""
    result = subprocess.run([gcov, '--json-format', '--stdout', '--object-directory', str(data_file.parent), str(data_file)],
                            capture_output=True, cwd=data_file.parent)
    if result.returncode != 0:
        return None
    documents = []
    for line in result.stdout.decode('utf-8', 'replace').splitlines():
        line = line.strip()
        if line.startswith('{'):
            documents.append(json.loads(line))
    return documents


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--build', default='build/coverage')
    parser.add_argument('--sources', default='source/animation')
    parser.add_argument('--output')
    parser.add_argument('--gcov', default='gcov')
    arguments = parser.parse_args()
    build = pathlib.Path(arguments.build).resolve()
    sources = pathlib.Path(arguments.sources).resolve()

    # Executable lines and the executed ones per source file (a line counts once, executed when any object ran it).
    lines = {}
    data_files = sorted(build.rglob('*.gcda'))
    if not data_files:
        print(f'no .gcda files under {build}: build the coverage preset and run the tests first', file=sys.stderr)
        return 1
    for data_file in data_files:
        for document in gcov_json(arguments.gcov, data_file) or []:
            for entry in document.get('files', []):
                path = pathlib.Path(entry['file'])
                if not path.is_absolute():
                    path = (data_file.parent / path)
                try:
                    path = path.resolve()
                    path.relative_to(sources)
                except (ValueError, OSError):
                    continue
                counts = lines.setdefault(path, {})
                for line in entry.get('lines', []):
                    number = line['line_number']
                    counts[number] = counts.get(number, 0) + line['count']

    # The table: per file, then per directory, then the whole.
    rows = []
    total_lines = total_executed = 0
    for path in sorted(lines):
        counts = lines[path]
        executed = sum(1 for count in counts.values() if count > 0)
        rows.append((path.relative_to(sources).as_posix(), len(counts), executed))
        total_lines += len(counts)
        total_executed += executed
    out = ['| File | Lines | Executed | Coverage |', '|---|---:|---:|---:|']
    for name, count, executed in rows:
        out.append(f'| {name} | {count} | {executed} | {100.0 * executed / count:.1f} % |' if count else f'| {name} | 0 | 0 | — |')
    out.append(f'| **all of {sources.name}** | **{total_lines}** | **{total_executed}** | '
               f'**{100.0 * total_executed / max(total_lines, 1):.1f} %** |')
    text = '\n'.join(out) + '\n'
    print(text)
    if arguments.output:
        pathlib.Path(arguments.output).write_text(text, encoding='utf-8')
    return 0


if __name__ == '__main__':
    sys.exit(main())
