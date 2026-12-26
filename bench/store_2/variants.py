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
VISIT = "auto visit = [&](Handle e, uint32_t place, uint32_t slot) {"
ALWAYS = "auto visit = [&](Handle e, uint32_t place, uint32_t slot) __attribute__((always_inline)) {"
EXCLUDED = """        for (TypeId t : sparse_excl_)
            if (s.pool_get_at(s.pools[size_t(s.meta[t].pool)], slot)) return;
"""
HOISTED = """        for (const Pool* p : excluded)
            if (s.pool_index_at(*p, slot) >= 0) return;
"""
POOLS = """        if (sparse_[k]) pools[k] = &s.pools[size_t(s.meta[ids_[k]].pool)];
"""
WITH_EXCLUDED = POOLS + """    std::vector<const Pool*> excluded;
    for (TypeId t : sparse_excl_) excluded.push_back(&s.pools[size_t(s.meta[t].pool)]);
"""
ONCE = """visit(tb.ids[first + i], place + i, seats(tb.ids[first + i]).slot);"""
NAMED = """{
                    const Id e = tb.ids[first + i];
                    visit(e, place + i, seats(e).slot);
                }"""
select = [(DIRECT, SELECT)]
excluded = [(EXCLUDED, HOISTED), (POOLS, WITH_EXCLUDED)]
for name, changes in {
    "select": select,
    "inline": select + [(VISIT, ALWAYS)],
    "excluded": select + excluded,
    "both": select + excluded + [(VISIT, ALWAYS)],
    "named": select + excluded + [(VISIT, ALWAYS), (ONCE, NAMED)],
}.items():
    shutil.copytree(src, out / name / "core/include")
    p = out / name / "core/include/davinci/world.hpp"
    text = p.read_text()
    for was, now in changes:
        assert text.count(was) == 1, was
        text = text.replace(was, now)
    p.write_text(text)
