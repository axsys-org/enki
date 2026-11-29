#!/usr/bin/env python3
"""Compare native bytecode with unoptimized and P6 Reaver output, then execute it."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import hashlib
import re
from contextlib import nullcontext


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wisp", type=Path)
    parser.add_argument("test_binary", type=Path)
    parser.add_argument("--work-dir", type=Path,
                        help="retain the generated reference store for repeated native checks")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    wisp, test = args.wisp.resolve(), args.test_binary.resolve()
    kernels = sorted((root / "perf/workloads").glob("*/plan/kernel.rvr"))
    sources = sorted((root / "reaver/src").rglob("*.rvr")) + sorted(
        (root / "reaver/src").rglob("*.plan")) + kernels
    sources += [Path(__file__).resolve(), Path(__file__).with_name("plangrm-corpus.plan"),
                Path(__file__).with_name("plangrm-corpus.rvr"), wisp]
    digest = hashlib.sha256()
    for source in sources:
        digest.update(source.read_bytes())
    stamp = digest.hexdigest()
    context = (nullcontext(args.work_dir.resolve()) if args.work_dir else
               tempfile.TemporaryDirectory(prefix="plangrm-native-"))
    with context as work:
        work = Path(work)
        work.mkdir(parents=True, exist_ok=True)
        src = work / "src"
        if (work / "complete").exists() and (work / "complete").read_text() != stamp:
            raise RuntimeError("reference inputs changed; use a new --work-dir")
        if not (work / "complete").exists():
            shutil.copytree(root / "reaver/src", src, dirs_exist_ok=True)
            shutil.copyfile(Path(__file__).with_name("plangrm-corpus.plan"),
                            src / "plan/plangrm-corpus.plan")
            imports, seeds = [], []
            for kernel in kernels:
                name = "native-perf-" + kernel.parents[1].name
                text = kernel.read_text()
                shutil.copyfile(kernel, src / "reaver" / (name + ".rvr"))
                imports.append(f'(#bind {name} (#module {name}))')
                names = re.findall(r'\(define \(([^\s()]+)', text)
                seeds.extend(f'(#in {name} {function})' for function in names)
            template = Path(__file__).with_name("plangrm-corpus.rvr").read_text()
            template = '\n'.join(imports) + '\n' + template.replace(
                '(define workload-seeds [])', '(define workload-seeds [' + ' '.join(seeds) + '])')
            (src / "reaver/plangrm-corpus.rvr").write_text(template)
            boot = subprocess.run(
                [str(wisp), "--file-root", str(src), str(src / "plan"),
                 "plangrm-corpus", "main"], cwd=work, capture_output=True,
                text=True, timeout=900)
            (work / "reference.log").write_text(boot.stdout + boot.stderr)
            if boot.returncode:
                raise RuntimeError(boot.stdout[-8000:] + boot.stderr[-8000:])
            (work / "complete").write_text(stamp)
        env = dict(os.environ, PL_PLANGRM_CORPUS_STORE=str(work / "snap"),
                   PL_PLANGRM_FULL_CORPUS="1")
        subprocess.run([str(test)], env=env, check=True, timeout=120)


if __name__ == "__main__":
    main()
