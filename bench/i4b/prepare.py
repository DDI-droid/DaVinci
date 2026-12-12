#!/usr/bin/env python3
from pathlib import Path
import shutil
import sys

repo = Path(sys.argv[1]).resolve()
source = Path(__file__).with_name("input_router_bench.cpp")
target = repo / "bench" / "i4b" / "input_router_bench.cpp"
target.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(source, target)

cmake = repo / "bench" / "CMakeLists.txt"
text = cmake.read_text()
if "bench_input_router" not in text:
    text += """

add_executable(bench_input_router i4b/input_router_bench.cpp)
target_link_libraries(bench_input_router PRIVATE dv_core)
target_compile_options(bench_input_router PRIVATE ${DV_EXPERIMENT_FLAGS})
if(DV_I4B_BENCH_BASELINE)
  target_compile_definitions(bench_input_router PRIVATE DV_I4B_BENCH_BASELINE=1)
endif()
"""
    cmake.write_text(text)
