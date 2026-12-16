# Tool call token benchmark

Run from the repository root with an MCP-enabled build, Python 3.11 and
`tiktoken` (tested with 0.8.0). The first run downloads missing vocabularies
to `build/tiktoken` unless `TIKTOKEN_CACHE_DIR` is set.

```sh
cmake --build build --target mcp_lua
python3.11 benchmarks/tool_tokens.py > build/tool-tokens.csv
```

Each case runs twice through the local Lua runner and stdio calculator.
The first run executes the original block. The second records each call,
including tool failures. The script checks both results against an independent
expected value and checks the trace length against both runner counts.
The observer stays out of the token count.

The JSON comparison replays the same call sequence as text. The benchmark
measures serialized text with `encode_ordinary`, without contacting a model.
Every column counts tokens except `case`, `encoding` and `calls`.

| Column | Counted text |
| --- | --- |
| args_only | JSON arguments alone, e.g. `{"a":20,"b":22}` |
| json_calls | Name and arguments, e.g. `{"name":"calc_add","arguments":{"a":20,"b":22}}` |
| json_results | Compact JSON result of every tool, including intermediate values and errors |
| json_envelope | Serialized assistant and tool messages for one call per message, including IDs and escaped arguments |
| lua_block | Lua source with newlines and the surrounding `<code>` tags |
| lua_result | Compact JSON of the final block result |

The three JSON representations are alternatives. Compare `json_calls` to
`lua_block` for a compact action description, or `json_calls + json_results`
to `lua_block + lua_result` for the text exchanged once. The latter includes
the final result in both cases. The JSON side gets native tool results as
compact as the Lua bindings provide. No raw MCP envelopes are charged.

## Sample run

The following totals use `o200k_base`. Each action and result is counted once.

| Case | Calls | JSON actions | Lua block | JSON with results | Lua with result |
| --- | ---: | ---: | ---: | ---: | ---: |
| Single addition | 1 | 16 | 20 | 19 | 23 |
| Three chained calls | 3 | 55 | 50 | 64 | 64 |
| Recover from division by zero | 2 | 34 | 81 | 78 | 84 |
| Recover inside a composition | 3 | 52 | 83 | 99 | 86 |
| Sum squares through 1 | 2 | 35 | 48 | 41 | 51 |
| Sum squares through 5 | 10 | 183 | 48 | 213 | 51 |
| Sum squares through 25 | 50 | 934 | 48 | 1,096 | 52 |
| Sum squares through 100 | 200 | 3,853 | 48 | 4,609 | 52 |
| List and read example files, sum sizes | 16 | 290 | 137 | 788 | 149 |

With `cl100k_base`, the 200-call case measured 4,509 versus 52 tokens.
The filesystem case depends on files and metadata in `examples/`.

These are controlled traces. The benchmark excludes schemas, system prompts,
reasoning, repeated history, caching, final prose, provider-specific framing
and billing. Batching can change the message count. A different tool set
or an agent using a closed-form formula could avoid the loop entirely.
