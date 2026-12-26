# Writes a copy of the core headers for each way to write each()'s loop. Args: the core's include folder, the folder for the copies.
import pathlib, shutil, sys

src, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
LOOP = '''        uint32_t reached = 0;
        const detail::AtEnd marks([&] { (cols.mark(reached), ...); });
        while (reached < rows) {
            const uint32_t row = reached++;
            f(Handle(ids[row]), cols.at(row)...);
        }
'''
FOR_MIN = '''        uint32_t row = 0;
        const detail::AtEnd marks([&] { (cols.mark(std::min(row + 1, rows)), ...); });
        for (; row < rows; ++row) f(Handle(ids[row]), cols.at(row)...);
'''
CATCH = '''        uint32_t row = 0;
        try {
            for (; row < rows; ++row) f(Handle(ids[row]), cols.at(row)...);
        } catch (...) {
            (cols.mark(row + 1), ...);
            throw;
        }
        (cols.mark(rows), ...);
'''
BLOCKS = '''        each_block(tb, rows, [&](uint32_t first, uint32_t, uint32_t n) {
            for (uint32_t i = 0; i < n; ++i) f(Handle(ids[first + i]), cols.at(first + i)...);
        });
        (cols.mark(rows), ...);
'''
PLAIN = '''        for (uint32_t row = 0; row < rows; ++row) f(Handle(ids[row]), cols.at(row)...);
        (cols.mark(rows), ...);
'''
DIRECT = "reinterpret_cast<T*>(kTag ? s.tag_dummy : t.cols[column].data)"
SELECT = "reinterpret_cast<T*>(t.cols[column].elem ? t.cols[column].data : s.tag_dummy)"
for name, loop, select in [("min", FOR_MIN, False), ("catch", CATCH, False), ("blocks", BLOCKS, False), ("plain", PLAIN, False), ("select", LOOP, True), ("plainselect", PLAIN, True)]:
    shutil.copytree(src, out / name / "core/include")
    p = out / name / "core/include/davinci/world.hpp"
    text = p.read_text()
    assert LOOP in text and DIRECT in text
    text = text.replace(LOOP, loop)
    if select:
        text = text.replace(DIRECT, SELECT)
    p.write_text(text)
