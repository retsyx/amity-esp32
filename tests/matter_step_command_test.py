#!/usr/bin/env python3
"""What Amity answers to a Matter volume step, run on its own command handler."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from slice_support import function


ROOT = Path(__file__).resolve().parents[1]
PREFIX = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
using esp_err_t=int;
constexpr esp_err_t ESP_OK=0,ESP_FAIL=-1;
using CHIP_ERROR=int;
constexpr CHIP_ERROR CHIP_NO_ERROR=0;
enum class Status {Success,Failure,InvalidCommand,ConstraintError,UnsupportedCommand};
namespace LevelControl {
enum class StepModeEnum:uint8_t {kUp,kDown,kUnknownEnumValue};
namespace Commands {
namespace Step {constexpr uint32_t Id=2;struct DecodableType {StepModeEnum stepMode;uint8_t stepSize;};}
namespace StepWithOnOff {constexpr uint32_t Id=6;}
}
}
namespace chip {
namespace TLV {struct TLVReader {LevelControl::Commands::Step::DecodableType value;};}
namespace app {
struct ConcreteCommandPath {uint32_t mCommandId;};
struct CommandHandler {
    std::vector<Status> answers;
    void AddStatus(const ConcreteCommandPath&,Status status){answers.push_back(status);}
};
namespace DataModel {
template<class T> CHIP_ERROR Decode(TLV::TLVReader& reader,T& command){command=reader.value;return CHIP_NO_ERROR;}
}
}
}
std::atomic<bool> controller_enabled{true};
std::vector<int> steps;
esp_err_t step_volume(bool up,uint8_t size){steps.push_back(up?size:-size);return ESP_OK;}
'''
SUITE = r'''
using LevelControl::StepModeEnum;
static Status answer(uint32_t command,StepModeEnum mode,uint8_t size){
    chip::app::CommandHandler handler;chip::TLV::TLVReader reader{{mode,size}};
    // The SDK's own handler must not run as well.
    assert(level_command({command},reader,&handler)!=ESP_OK&&handler.answers.size()==1);
    return handler.answers.front();
}
int main(){
    namespace Commands=LevelControl::Commands;
    assert(answer(Commands::Step::Id,StepModeEnum::kUp,3)==Status::Success);
    assert(answer(Commands::Step::Id,StepModeEnum::kDown,255)==Status::Success);
    assert((steps==std::vector<int>{3,-255}));steps.clear();
    // The Matter specification: a step of no size has no effect and is an invalid command.
    for(const auto mode:{StepModeEnum::kUp,StepModeEnum::kDown}){
        const auto status=answer(Commands::Step::Id,mode,0);
        if(status!=Status::InvalidCommand)std::fprintf(stderr,"A step of size 0 was answered with status %d\n",static_cast<int>(status));
        assert(status==Status::InvalidCommand);
    }
    // Amity does not support the step that also switches, whatever its size.
    for(const uint8_t size:{0,3})assert(answer(Commands::StepWithOnOff::Id,StepModeEnum::kUp,size)==Status::UnsupportedCommand);
    assert(steps.empty());
    std::puts("PASS Matter volume steps: one of no size is an invalid command and presses nothing");
}
'''


def main():
    matter = (ROOT / 'components/amity_matter/amity_matter.cpp').read_text()
    code = PREFIX + function(matter, 'template <class Command>\nStatus step_command(')
    code += function(matter, 'esp_err_t level_command(') + SUITE
    with tempfile.TemporaryDirectory(prefix='amity-matter-step-') as directory:
        cpp, binary = Path(directory) / 'test.cpp', Path(directory) / 'test'
        cpp.write_text(code)
        subprocess.run(shlex.split(os.environ.get('CXX', 'c++')) + [
            '-std=c++17', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
            str(cpp), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
