"""Measure Lua source vs JSON tool descriptions for the same observed calls."""

import argparse
import json
import os
import re
import subprocess
from pathlib import Path

import tiktoken

ROOT = Path(__file__).resolve().parents[1]
EXAMPLES = ROOT / "examples"

# Capture the actual tools, arguments and results in a second run. This observer
# is never counted as generated code. Rethrow failures to preserve control flow.
OBSERVER = """
local trace = {}
local function watch(t, prefix, fields)
    for name,fn in pairs(t) do
        t[name] = function(...)
            local ok,result = pcall(fn,...)
            local args = ...
            if fields and type(args) ~= "table" then
                args = {}
                for i,key in ipairs(fields[name]) do args[key] = select(i,...) end
            end
            trace[#trace+1] = {name=prefix.."_"..name, arguments=args, result=result}
            if not ok then error(result, 0) end
            return result
        end
    end
end
for alias,server in pairs(mcp()) do watch(server, alias) end
if fs then
    watch(fs(), "fs", {ls={"dir"}, size={"path"}, read={"path","offset","max_bytes"}})
end
local function run()
%s
end
local result,err = run()
assert(result ~= nil, tostring(err))
return {trace=trace, result=result}
"""


def compact(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"), allow_nan=False)


def cases():
    yield "single", "return mcp().calc.add{a=20,b=22}", ["calc"], 42
    yield "chain", (EXAMPLES / "calculator.lua").read_text(), ["calc"], {
        "total": 42, "per_person": 21
    }
    yield "recovery", (EXAMPLES / "recover.lua").read_text(), ["calc"], 42
    yield "composition", (EXAMPLES / "compose.lua").read_text(), ["calc"], 43
    loop = (EXAMPLES / "sum_squares.lua").read_text()
    for n in (1, 5, 25, 100):
        yield f"squares-{n}", loop.replace("1,100", f"1,{n}"), ["sq", "sum"], (
            n * (n + 1) * (2 * n + 1) // 6
        )
    files = list(EXAMPLES.glob("*.lua"))
    yield "files", (EXAMPLES / "files.lua").read_text(), ["calc"], {
        "files": len(files), "bytes": sum(p.stat().st_size for p in files)
    }


def observe(build, name, source, aliases, expected):
    command = [build / "mcp_lua", "--stats"]
    for alias in aliases:
        command.extend(["--mcp-stdio", f"{alias}={build / 'mcp_calculator'}"])
    if name == "files":
        command.extend(["--workdir", EXAMPLES])

    def run(code):
        proc = subprocess.run(command, input=code, text=True, capture_output=True, timeout=60)
        if proc.returncode:
            raise RuntimeError(f"{name} failed\n{proc.stderr}")
        counts = re.search(r"\bcalls=(\d+) fs_calls=(\d+)", proc.stderr)
        if counts is None:
            raise ValueError(f"Missing runner statistics for {name}")
        return json.loads(proc.stdout), sum(map(int, counts.groups()))

    block = "<code>\n" + source.strip() + "\n</code>"
    final, count = run(block)
    observed, observed_count = run(OBSERVER % source)
    if not (final == expected == observed["result"]
            and count == observed_count == len(observed["trace"])):
        raise ValueError(f"Result or call count mismatch in {name}")
    return block, observed["trace"], final


def measure(encoding, block, trace, final):
    def tokens(text):
        return len(encoding.encode_ordinary(text))

    args_only = calls = results = envelope = 0
    for i, step in enumerate(trace):
        args = compact(step["arguments"])
        result = compact(step["result"])
        args_only += tokens(args)
        calls += tokens(compact({"name": step["name"], "arguments": step["arguments"]}))
        results += tokens(result)
        # Serialized message text, not the API's internal model formatting.
        call_id = f"call_{i}"
        tool = {"id": call_id, "type": "function",
                "function": {"name": step["name"], "arguments": args}}
        envelope += tokens(compact({"role": "assistant", "tool_calls": [tool]}))
        envelope += tokens(compact({"role": "tool", "tool_call_id": call_id, "content": result}))
    return [len(trace), args_only, calls, results, envelope, tokens(block), tokens(compact(final))]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build")
    opts = parser.parse_args()
    build = opts.build.resolve()
    os.environ.setdefault("TIKTOKEN_CACHE_DIR", str(build / "tiktoken"))
    samples = {name: observe(build, name, src, aliases, expected)
               for name, src, aliases, expected in cases()}
    print("encoding,case,calls,args_only,json_calls,json_results,json_envelope,lua_block,lua_result")
    for name in ("o200k_base", "cl100k_base"):
        encoding = tiktoken.get_encoding(name)
        for case, sample in samples.items():
            print(name, case, *measure(encoding, *sample), sep=",")


if __name__ == "__main__":
    main()
