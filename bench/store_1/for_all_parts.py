# Makes the id benchmark of PR #39 build with the branch of all five parts, which names its fields otherwise; it counts no bytes there.
import re, sys

text = open(sys.argv[1]).read()
text, found = re.subn(r"(size_t index_bytes\(\) const \{\n).*?\n    \}\n", r"\1        return 0;\n    }\n", text, flags=re.S)
assert found == 1
open(sys.argv[2], "w").write(text.replace("live_entities()", "index.live").replace("id_table", "index"))
