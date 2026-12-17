"""Compare Lua hook intervals using a Release build of mcp_lua."""

import argparse
import random
import statistics
import subprocess
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("build/mcp_lua"))
    parser.add_argument("--iterations", type=int, default=3_000_000)
    parser.add_argument("--repeats", type=int, default=9)
    args = parser.parse_args()
    if args.iterations < 1 or args.repeats < 1:
        parser.error("iterations and repeats must be positive")

    n = args.iterations
    code = f"local s=0; for i=1,{n} do s=s+i end; return s"
    modes = ["normal", "profiling", "precise"]
    samples = {mode: [] for mode in modes}
    counts = {}
    rng = random.Random(42)
    # Warm up each mode once. mcp_lua starts timing after tool discovery.
    for run in range(args.repeats + 1):
        rng.shuffle(modes)
        for mode in modes:
            proc = subprocess.run(
                [str(args.binary.resolve()), "--stats", "--lua-metering", mode],
                input=code, text=True, capture_output=True, check=True,
            )
            if int(proc.stdout) != n * (n + 1) // 2:
                raise ValueError("Unexpected Lua result")
            metrics = next(line for line in proc.stderr.splitlines()
                           if line.startswith("lua_bytes="))
            fields = dict(item.split("=", 1) for item in metrics.split())
            counts[mode] = int(fields["instructions"])
            if run:
                samples[mode].append(float(fields["elapsed_ms"]))

    baseline = statistics.median(samples["normal"])
    print("mode        instructions   median_ms   relative")
    for mode, values in samples.items():
        ms = statistics.median(values)
        print(f"{mode:10}  {counts[mode]:12,d}  {ms:10.3f}  {ms/baseline:8.2f}x")


if __name__ == "__main__":
    main()
