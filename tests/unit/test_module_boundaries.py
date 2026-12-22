#!/usr/bin/env python3
"""Check that the independent builds and the direct C entries use one codebase."""

from graphlib import TopologicalSorter
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
KERNEL = ROOT / "kernel/sched_ext"
LOCAL_INCLUDE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)


def includes(path: Path) -> list[Path]:
    names = LOCAL_INCLUDE.findall(path.read_text(encoding="utf-8"))
    return [(path.parent / name).resolve() for name in names]


def check_entry(entry: Path, directory: Path, pattern: str) -> None:
    expected = set(directory.glob(pattern))
    actual = [path for path in includes(entry) if path.match(pattern)]
    if not expected or sorted(actual) != sorted(expected):
        raise AssertionError(f"{entry.name} must include every {pattern} exactly once")


def check_layers(directory: Path) -> None:
    # Include interfaces are the allowed source dependencies. Reject accidental
    # inclusion of another implementation and cycles between modules.
    modules = {path.stem for path in directory.glob("*.c")}
    graph = TopologicalSorter()
    for module in sorted(modules):
        dependencies = set()
        for suffix in (".c", ".h"):
            path = directory / (module + suffix)
            if not path.exists():
                continue
            for header in includes(path):
                if header.suffix == ".c":
                    raise AssertionError(f"{path.name} includes {header.name}")
                if header.parent == directory and header.stem in modules - {module}:
                    dependencies.add(header.stem)
        graph.add(module, *sorted(dependencies))
    tuple(graph.static_order())  # Raises CycleError with the offending chain.


def main() -> None:
    runtime = ROOT / "userspace/runtime"
    bridge = KERNEL / "bridge"
    check_entry(ROOT / "orchestra_paper_cpu_demo/orchestra_paper_cpu.c", runtime, "*.c")
    check_entry(bridge / "orchestra_bridge.c", bridge / "src", "*.c")
    check_entry(KERNEL / "bpf/orchestra_sched.bpf.c", KERNEL / "bpf", "*.bpf.h")
    check_layers(runtime)
    check_layers(bridge / "src")
    print("PASS module dependencies and compatibility entry coverage")


if __name__ == "__main__":
    main()
