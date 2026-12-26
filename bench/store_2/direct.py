# Marks a row through its table's column where one is at hand. Arg: the checkout to change.
import pathlib, sys

root = pathlib.Path(sys.argv[1])
def change(path, pairs):
    p = root / path
    text = p.read_text()
    for was, now in pairs:
        assert text.count(was) == 1, was
        text = text.replace(was, now)
    p.write_text(text)

change("core/include/davinci/store.hpp", [('''        set_bit(m.blocks[block].dirty, place & kRowMask);
        m.changed[block] = true;
        changed_types.data[t] = true;
    }
''', '''        set_bit(m.blocks[block].dirty, place & kRowMask);
        m.changed[block] = true;
        changed_types.data[t] = true;
    }
    DV_INLINE void mark_row(const Column& c, TypeId t, uint32_t row, uint32_t block) {
        set_bit(c.dirty, row);
        meta.data[t].changed[block] = true;
        changed_types.data[t] = true;
    }
''')])
change("core/src/store.cpp", [
    ("        mark_placed(at, tb.types[i]);\n", "        mark_row(c, tb.types[i], row, at >> kBlockShift);\n"),
    ("            if (get_bit(c.dirty, last)) mark_placed(to, t.types[i]);\n", "            if (get_bit(c.dirty, last)) mark_row(c, t.types[i], row, to >> kBlockShift);\n"),
    ("        if (get_bit(sc.dirty, srow)) mark_placed(place, t);\n", "        if (get_bit(sc.dirty, srow)) mark_row(dc, t, drow, place >> kBlockShift);\n"),
])
