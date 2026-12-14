# SPDX-License-Identifier: GPL-3.0-or-later
# Isolated host-side regression; mock queue, not a real GPU or Xbox test.
import pathlib
import subprocess
import tempfile
root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "pcsx2-uwp/src/EmbeddedHubCore.cpp").read_text(encoding="utf-8")
query = source[source.index("float read_effective_scale(){"):source.index("int read_quick(int id){")]
case = source[source.index("  case 17: {"):source.index("  case 18:")]
harness = r'''
#include <cassert>
#include <cmath>
#include <functional>
#include <iostream>
static float actual=1.0f;
static float GSGetEffectiveUpscaleMultiplier(){return actual;}
namespace MTGS {
 bool open=true; unsigned waits=0; std::function<void()> command;
 bool IsOpen(){return open;}
 void RunOnGSThread(std::function<void()> f){assert(!command);command=std::move(f);}
 void WaitGS(bool sync){assert(!sync);++waits;assert(command);auto f=std::move(command);command={};f();}
}
''' + query + 'int read_quick(int id){switch(id){' + case + r'''
 default:return 0;}}
int main(){actual=2;assert(read_quick(17)==2);actual=1;assert(read_quick(17)==1);
 actual=6;assert(read_quick(17)==6);assert(MTGS::waits==3);
 MTGS::open=false;assert(read_quick(17)==0);assert(MTGS::waits==3);
 std::cout<<"PS2 effective GS scale: 6 assertions passed (mock GS queue)\\n";}
'''
with tempfile.TemporaryDirectory() as directory:
    src = pathlib.Path(directory) / "test.cpp"
    exe = pathlib.Path(directory) / "test"
    src.write_text(harness, encoding="utf-8")
    subprocess.run(["g++","-std=c++20","-Wall","-Wextra","-Werror","-fsanitize=undefined",str(src),"-o",str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
