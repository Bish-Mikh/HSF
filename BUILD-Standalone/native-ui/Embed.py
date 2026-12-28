from pathlib import Path

root = Path(__file__).resolve().parent
data = (root / "fg_ui.fatbin").read_bytes()
lines = [",".join(f"0x{x:02x}" for x in data[i:i+16]) for i in range(0,len(data),16)]
(root / "fg_ui_image.h").write_text("#pragma once\n#include <cstdint>\ninline constexpr std::uint8_t kNativeUiImage[] = {\n"
    + ",\n".join(lines) + "\n};\n", encoding="ascii")
