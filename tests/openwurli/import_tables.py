# SPDX-License-Identifier: GPL-3.0-or-later
"""Copy OpenWurli 0.10.0's generated literals into the standalone C++ port."""
from pathlib import Path
import re

root = Path(__file__).resolve().parents[2]
src = root / 'third_party/openwurli/crates/openwurli-dsp/src'
dest = root / 'src/synthesis/effects/openwurli'
header = """// SPDX-License-Identifier: GPL-3.0-or-later
// Generated from OpenWurli 0.10.0 by tests/openwurli/import_tables.py.
"""


def array(text, name):
    body = re.search(rf'(?:static|const) {name}: .*? = (\[.*?\]);', text, re.S)[1]
    body = re.sub(r'//[^\n]*', '', body)
    body = re.sub(r'\b\w+: |(?:HammerNote|HammerGrade|AirDragLaw) ', '', body)
    return body.translate(str.maketrans('[]()', '{}{}'))


hammer = (src / 'hammer_tables.rs').read_text()
drag = (src / 'air_drag_tables.rs').read_text()
with (dest / 'wurli_mechanics.inc').open('w') as out:
    out.write(header)
    for name, value in re.findall(r'pub const (\w+): f64 = (.*?);', hammer):
        out.write(f'constexpr double {name} = {value};\n')
    for source, name, decl in [(hammer, 'GRADES', 'HammerGrade grades[3]'),
                               (hammer, 'NOTES', 'HammerNote notes[kNumKeys]'),
                               (drag, 'AIR_DRAG', 'AirDragLaw drag[kNumKeys]')]:
        data = re.sub(r'\n +\n', '\n', array(source, name))
        out.write(f'constexpr {decl} = {data};\n')

weights = (src / 'mlp_weights.rs').read_text()
with (dest / 'wurli_mlp_weights.inc').open('w') as out:
    out.write(header + 'constexpr int kHiddenSize = 16, kNumOutputs = 11;\n')
    for name, dims in re.findall(r'pub const (\w+): (\[.*?\]) = ', weights):
        sizes = ''.join(f'[{n}]' for n in reversed(re.findall(r'; (\d+)', dims)))
        cpp = name.replace('TARGET_MEANS', 'TargetMeans').replace('TARGET_STDS', 'TargetStds')
        out.write(f'constexpr double k{cpp}{sizes} = {array(weights, name)};\n')

# Every key in this release has a solder-lump law, including the voiced bass keys.
pickup = (src / 'pickup_lump_tables.rs').read_text()
laws = re.findall(r'(\d+),\s+PickupLawTable \{([^}]+)\}', pickup)
assert [int(n) for n, _ in laws] == list(range(33, 97))
with (dest / 'wurli_pickup_tables.cpp').open('w') as out:
    out.write(header + '#include "wurli_pickup.h"\n\nnamespace openwurli {\n')
    for name, size, values in re.findall(r'static ([YM]_\d+): \[f64; (\d+)\] = \[(.*?)\];', pickup, re.S):
        out.write(f'  constexpr double {name}[{size}] = {{{values}  }};\n')
    out.write('  const PickupLawTable kPickupLaws[64] = {\n')
    for n, fields in laws:
        values = re.findall(r': &?([^,]+),', fields)
        assert values[-2:] == [f'Y_{n}', f'M_{n}']
        out.write('    { ' + ', '.join(values) + f', int(sizeof(Y_{n}) / sizeof(double)) }},\n')
    out.write('  };\n} // namespace openwurli\n')
