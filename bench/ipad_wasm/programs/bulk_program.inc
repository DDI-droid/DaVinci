// The tick as a sequence of whole-column host ops; the caller never touches per-element data.
extern "C" void dv_bulk_prepare() {
    dv_sub(SDX, SBX, SAX);
    dv_sub(SDY, SBY, SAY);
    dv_mul(TMP, SDX, SDX);
    dv_mul(SL2, SDY, SDY);
    dv_add(SL2, TMP, SL2);
    dv_grid_make(SAX, SAY, SDX, SDY);
}

extern "C" void dv_bulk_tick(float dt) {
    const float g = -9.8f, k = -1.5f;
    dv_add_s(VY, g * dt);
    dv_axpy(X, dt, VX);
    dv_axpy(Y, dt, VY);
    dv_grid_pairs(X, Y, R, PB, PS);
    dv_gather(PX, X, PB);
    dv_gather(PY, Y, PB);
    dv_gather(PR, R, PB);
    dv_gather(QAX, SAX, PS);
    dv_gather(QAY, SAY, PS);
    dv_gather(QDX, SDX, PS);
    dv_gather(QDY, SDY, PS);
    dv_gather(QL2, SL2, PS);
    dv_sub(UX, PX, QAX);
    dv_mul(UX, UX, QDX);
    dv_sub(UY, PY, QAY);
    dv_mul(UY, UY, QDY);
    dv_add(T, UX, UY);
    dv_div(T, T, QL2);
    dv_clamp(T, 0.f, 1.f);
    dv_mul(CX, T, QDX);
    dv_add(CX, CX, QAX);
    dv_sub(NX, PX, CX);
    dv_mul(CY, T, QDY);
    dv_add(CY, CY, QAY);
    dv_sub(NY, PY, CY);
    dv_mul(D2, NX, NX);
    dv_mul(TMP, NY, NY);
    dv_add(D2, D2, TMP);
    dv_mul(R2, PR, PR);
    dv_select_idx(CI, D2, 1e-12f, R2);
    dv_gather(CB, PB, CI);
    dv_gather(CNX, NX, CI);
    dv_gather(CNY, NY, CI);
    dv_gather(CD2, D2, CI);
    dv_gather(CR, PR, CI);
    dv_sqrt(CD, CD2);
    dv_div(CNX, CNX, CD);
    dv_div(CNY, CNY, CD);
    dv_sub(PEN, CR, CD);
    dv_mul(TMP, CNX, PEN);
    dv_scatter_add(X, CB, TMP);
    dv_mul(TMP, CNY, PEN);
    dv_scatter_add(Y, CB, TMP);
    dv_gather(CVX, VX, CB);
    dv_gather(CVY, VY, CB);
    dv_mul(CVX, CVX, CNX);
    dv_mul(CVY, CVY, CNY);
    dv_add(VN, CVX, CVY);
    dv_scale(IMP, VN, k);
    dv_select_lt0(IMP, VN, IMP);
    dv_mul(TMP, IMP, CNX);
    dv_scatter_add(VX, CB, TMP);
    dv_mul(TMP, IMP, CNY);
    dv_scatter_add(VY, CB, TMP);
}
