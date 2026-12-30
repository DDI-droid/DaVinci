# Puts the measuring code into a tree: prepare.py <tree>
import pathlib, shutil, sys
tree, here = pathlib.Path(sys.argv[1]), pathlib.Path(__file__).parent
def sub(path, a, b):
    s = (tree / path).read_text().replace('\r\n', '\n')
    assert s.count(a) == 1, (path, a, s.count(a))
    (tree / path).write_text(s.replace(a, b))
shutil.copy(here / 'pass_bench.cpp', tree / 'tests/gpu/pass_bench.cpp')
sub('tests/CMakeLists.txt', 'gpu/one_pass_test.cpp', 'gpu/one_pass_test.cpp gpu/pass_bench.cpp')
sub('core/apple/metal_device.mm', '        if (oldest.work.status < MTLCommandBufferStatusCompleted) return;\n',
    '        if (oldest.work.status < MTLCommandBufferStatusCompleted) return;\n        dv_gpu_seconds += oldest.work.GPUEndTime - oldest.work.GPUStartTime;\n')
sub('core/apple/metal_device.mm', '\nnamespace dv::render {\n', '\nextern double dv_gpu_seconds;\ndouble dv_gpu_seconds = 0;\nnamespace dv::render {\n')
