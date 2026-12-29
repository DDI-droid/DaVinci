import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).parent))
import profiles
out = pathlib.Path("chance-out"); out.mkdir(exist_ok=True)
step = next(s for s in profiles.PASSES if s["tag"] == "lossy")
profiles.shape(step, out)
for test in ("old: the newest value of a latest-only key survives a lost datagram", "quic fit: the newest value of a latest-only key survives a lost datagram"):
    results = [profiles.run_one("./build/tests/quic/dv_quic_tests", test, step, out / "log.txt")[0] for _ in range(250)]
    print(f"RESULT {test[:8]} passed {sum(results)} of {len(results)}", flush=True)
