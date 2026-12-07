// AOT runner: brute (scalar), grid (scalar), bulk (native orchestration of host column ops).
#include <cstdlib>
#include "bench2.h"
#include "grid.h"

extern "C" {
void dv_tick(Body*, int, const Seg*, int, float);
void dv_grid_tick(Body*, int, const SegX*, const int*, const int*, unsigned*, unsigned*, float);
void dv_bulk_prepare();
void dv_bulk_tick(float);
void bulk_setup(int, int);
double bulk_checksum();
long bulk_calls();
int bulk_pairs();
int bulk_contacts();
}

static Body B[DV_MAXB];
static Seg S[DV_NS];
static SegX SX[DV_NS];
static int ST[DV_NC + 1], IT[DV_MAXITEMS], CU[DV_NC];
static unsigned STAMP[DV_NS], Q;

int main(int argc, char** argv) {
    if (argc < 4) { fprintf(stderr, "usage: run_native brute|grid|bulk nb ticks [label]\n"); return 2; }
    std::string mode = argv[1];
    int nb = atoi(argv[2]), ticks = atoi(argv[3]);
    std::string label = argc > 4 ? argv[4] : "aot-" + mode;
    const float DT = 1.f / 60.f;
    if (mode == "brute") {
        dv_bench(label, nb, ticks, [&] { dv_init(B, nb, S, DV_NS); }, [&] { dv_tick(B, nb, S, DV_NS, DT); }, [&] { return dv_checksum(B, nb); });
    } else if (mode == "grid") {
        dv_bench(
            label, nb, ticks,
            [&] {
                dv_init(B, nb, S, DV_NS);
                dv_segx(SX, S, DV_NS);
                if (dv_grid_build(ST, IT, CU, SX, DV_NS) < 0) { fprintf(stderr, "grid overflow\n"); exit(3); }
            },
            [&] { dv_grid_tick(B, nb, SX, ST, IT, STAMP, &Q, DT); }, [&] { return dv_checksum(B, nb); });
    } else if (mode == "bulk") {
        dv_bench(label, nb, ticks, [&] { bulk_setup(nb, DV_NS); dv_bulk_prepare(); }, [&] { dv_bulk_tick(DT); }, [] { return bulk_checksum(); },
                 bulk_calls);
        printf("      last tick: candidate pairs=%d contacts=%d\n", bulk_pairs(), bulk_contacts());
    }
    return 0;
}
