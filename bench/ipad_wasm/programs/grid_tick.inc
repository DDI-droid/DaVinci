// Scalar fused loop of the grid algorithm; op order mirrors bulk_program.inc exactly (Jacobi contacts).
extern "C" void dv_grid_tick(Body* b, int nb, const SegX* s, const int* start, const int* items, unsigned* stamp, unsigned* qctr, float dt) {
    const float g = -9.8f, k = -1.5f;
    for (int i = 0; i < nb; ++i) {
        Body& p = b[i];
        p.vy += g * dt;
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        const float x0 = p.x, y0 = p.y, vx0 = p.vx, vy0 = p.vy, r = p.r;
        dv_grid_query(start, items, stamp, ++*qctr, x0, y0, r, [&](int j) {
            const SegX& q = s[j];
            float ux = (x0 - q.ax) * q.dx;
            float uy = (y0 - q.ay) * q.dy;
            float t = (ux + uy) / q.len2;
            t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
            float nx = x0 - (t * q.dx + q.ax);
            float ny = y0 - (t * q.dy + q.ay);
            float d2 = nx * nx + ny * ny;
            float r2 = r * r;
            if (d2 < r2 && d2 > 1e-12f) {
                float d = __builtin_sqrtf(d2);
                nx = nx / d;
                ny = ny / d;
                float pen = r - d;
                p.x += nx * pen;
                p.y += ny * pen;
                float vn = vx0 * nx + vy0 * ny;
                float imp = vn * k;
                if (vn < 0.f) {
                    p.vx += imp * nx;
                    p.vy += imp * ny;
                }
            }
        });
    }
}
