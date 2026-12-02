"""Write the DSP's chain_params + ui_hierarchy (dumped by tests/harness.c) into
src/module.json, so the static copy can never drift from what the DSP serves."""
import json, sys
dump = json.load(open(sys.argv[1], encoding="utf-8"))
path = sys.argv[2]
mod = json.load(open(path, encoding="utf-8"))
mod["capabilities"]["chain_params"] = dump["chain_params"]
mod["capabilities"]["ui_hierarchy"] = dump["ui_hierarchy"]
with open(path, "w", encoding="utf-8", newline="\n") as f:
    json.dump(mod, f, indent=2, ensure_ascii=False)
    f.write("\n")
print(f"module.json synced: {len(dump['chain_params'])} params")
