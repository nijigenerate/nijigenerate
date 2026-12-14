"""Embed the checked-in body template without oversized C++ string literals."""

import sys
from pathlib import Path

source = Path(sys.argv[1]).read_text(encoding="utf-8")
symbol = sys.argv[3] if len(sys.argv) > 3 else "m40TemplateChunks"
delimiter = "ng_body_json"
if ")" + delimiter + '"' in source:
    raise ValueError("Unexpected raw C++ string delimiter in body template")
fragments = [source[i:i + 8192] for i in range(0, len(source), 8192)]
header = [
    "#pragma once",
    "#include <string_view>",
    "namespace nijigenerate::autorig::fit3d::detail {",
    f"inline constexpr std::string_view {symbol}[]{{",
    *(f'    R"{delimiter}({fragment}){delimiter}",' for fragment in fragments),
    "};",
    "}",
]
output = Path(sys.argv[2])
output.parent.mkdir(parents=True, exist_ok=True)
output.write_text("\n".join(header) + "\n", encoding="utf-8")
