#!/usr/bin/env python3
"""Derive deterministic touch gesture fixtures without copying game assets."""
from pathlib import Path
import argparse
import math
p=argparse.ArgumentParser(); p.add_argument('--output', required=True, type=Path); a=p.parse_args()
radius=100.0; travel=80.0; seconds=0.1
axis=lambda value:max(-128,min(127,round(value)))
values={
 'kRadius':radius, 'kTravel':travel, 'kFrame':1.0/60.0,
 'kStrokeForward':axis(travel*128.0/(radius*8.0*seconds)),
 'kStrokeBackward':axis(-2.0*travel*128.0/(radius*8.0*seconds)),
 'kBeginNs':int(1e9), 'kMoveNs':int(1e9+seconds*1e9),
 'kReverseNs':int(1e9+seconds*2.0*1e9), 'kExpiredNs':int(2e9),
 'kCrossfadeHalfNs':int(150e6/2), 'kCrossfadeDoneNs':int(150e6),
 'kMovePixels':40.0, 'kMoveNsDelta':int(100e6), 'kReverseNsDelta':int(200e6),
}
text='#pragma once\n#include <cstdint>\nnamespace activity_samples {\n'
for name,value in values.items():
 typ='double' if isinstance(value,float) else 'int32_t' if 'Stroke' in name else 'uint64_t'
 text+=f'inline constexpr {typ} {name} = {value!r};\n'
text+='}\n'
a.output.parent.mkdir(parents=True,exist_ok=True); a.output.write_text(text)
