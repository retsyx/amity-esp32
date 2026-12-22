#!/usr/bin/env python3
"""Compile the actual startup profile with empty, sparse and full settings."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = r'''
#include "board_pins.h"
#include <cassert>
int main() {
 const auto& profile=amity::board_profile;
 assert(profile.tentacle_count==EXPECTED_COUNT);
 unsigned mask=0;for(unsigned id=0;id<profile.tentacle_count;++id)if(cec::connector_enabled(profile,id))mask|=1u<<id;
 assert(mask==EXPECTED_MASK);
 // Every wire in order: the adapter, 1 for its Source side, and the GPIO.
 const int expected[][3]={EXPECTED_WIRES};
 assert(sizeof(expected)/sizeof(expected[0])==2u*profile.tentacle_count);
 for(unsigned n=0;n<2u*profile.tentacle_count;++n){
  const auto& wire=profile.ports[n];
  assert(wire.tentacle_id==expected[n][0]&&(wire.side==cec::Side::Back)==(expected[n][1]==1)&&wire.gpio==expected[n][2]);
 }
 const auto output=[](int pin){return pin>=0&&pin<49&&pin!=46;};
 const auto input=[](int pin){return pin>=0&&pin<49;};
 assert((cec::validate_board_profile(profile,output,nullptr,0,input)==cec::ProfileError::None)==EXPECTED_VALID);
}
'''


def settings(pairs):
    lines = ['#define CONFIG_AMITY_BOARD_RESET_GPIO -1']
    for index in range(4):
        front, back = pairs.get(index, (-1, -1))
        lines += [f'#define CONFIG_AMITY_TENTACLE{index}_FRONT_GPIO {front}',
                  f'#define CONFIG_AMITY_TENTACLE{index}_BACK_GPIO {back}']
    return '\n'.join(lines) + '\n'


def wires(pairs):
    return ','.join(f'{{{index},{side},{gpio}}}' for index in range(4)
                    for side, gpio in enumerate(pairs.get(index, (-1, -1))))


cases = [('empty', {}, 4, 0, True),
         ('sparse-fourth', {3: (9, 44)}, 4, 8, True),
         ('full', {0: (1, 2), 1: (5, 6), 2: (7, 8), 3: (9, 44)}, 4, 15, True),
         ('partial-pair', {3: (9, -1)}, 4, 0, False),
         ('cec-collision', {2: (9, 44), 3: (9, 44)}, 4, 12, False)]
with tempfile.TemporaryDirectory(prefix='amity-profile-') as directory:
    temporary = Path(directory)
    (temporary/'test.cpp').write_text(source)
    for name, pairs, count, mask, valid in cases:
        (temporary/'sdkconfig.h').write_text(settings(pairs))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-I'+str(temporary), '-I'+str(root/'main'), '-I'+str(root/'components/cec/include'), '-I'+str(root/'components/amity_system/include'),
                        f'-DEXPECTED_COUNT={count}', f'-DEXPECTED_MASK={mask}', f'-DEXPECTED_VALID={int(valid)}',
                        f'-DEXPECTED_WIRES={wires(pairs)}',
                        str(temporary/'test.cpp'), '-o', str(temporary/'test')], check=True)
        subprocess.run([str(temporary/'test')], check=True)
        print('PASS startup profile:', name)
