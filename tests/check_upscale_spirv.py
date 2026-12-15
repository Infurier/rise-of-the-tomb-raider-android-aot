#!/usr/bin/env python3
"""upscale-v1: embedded SPIR-V must stay free of the Adreno traps.

No OpImageQuerySizeLod/OpImageQuerySize (textureSize) and no
float-controls execution modes (SignedZeroInfNanPreserve etc.), same
assertions as gfx/upscale/regen_shaders.py, run on the committed header
so CI catches a hand edit too.
"""
import pathlib, re, sys

hpp = pathlib.Path(__file__).resolve().parent.parent / "gfx/upscale/upscale_shaders.hpp"
text = hpp.read_text()
arrays = re.findall(r"static const uint32_t (\w+)_SPV\[\] = \{([^}]*)\};", text)
assert [n for n, _ in arrays] == ["VERT", "FSR1_EASU", "FSR1_RCAS", "SGSR1"], arrays and [n for n, _ in arrays]
for name, body in arrays:
    words = [int(w, 16) for w in re.findall(r"0x([0-9a-f]{8})u", body)]
    assert words and words[0] == 0x07230203, name
    i, ops, modes = 5, set(), set()
    while i < len(words):
        wc, op = words[i] >> 16, words[i] & 0xFFFF
        assert wc and i + wc <= len(words), (name, i)
        ops.add(op)
        if op == 16:
            modes.add(words[i + 2])
        i += wc
    assert i == len(words), name
    assert not (ops & {103, 104}), (name, ops & {103, 104})
    assert not (modes & {4459, 4460, 4461, 4462, 4463}), (name, modes)
    print(name, len(words), "words OK, execution modes", sorted(modes))
print("upscale SPIR-V OK")
