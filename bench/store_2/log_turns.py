# Makes a checkout's node write how long each turn over 5 ms took. Arg: the checkout.
import pathlib, sys

p = pathlib.Path(sys.argv[1]) / "node/agent/host.cpp"
text = p.read_text()
was = "    return p.turns->call(kind, bytes, [&p] { return p.alive(); }, until);\n"
assert was in text
text = text.replace(was, '''    const uint64_t from = Turns::clock_ns();
    const Waited w = p.turns->call(kind, bytes, [&p] { return p.alive(); }, until);
    if (const double ms = double(Turns::clock_ns() - from) / 1e6; ms > 5)
        if (FILE* f = std::fopen("/tmp/turns.txt", "a")) std::fprintf(f, "%.1f ", ms), std::fclose(f);
    return w;
''')
if "#include <cstdio>" not in text:
    text = "#include <cstdio>\n" + text
p.write_text(text)
