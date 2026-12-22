// Gravity integration + brute-force circle-vs-segment collision; identical in every runtime.
extern "C" void dv_tick(Body* b, int nb, const Seg* s, int ns, float dt) {
    const float g = -9.8f, e = 0.5f;
    for (int i = 0; i < nb; ++i) {
        Body& p = b[i];
        p.vy += g * dt;
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        for (int j = 0; j < ns; ++j) {
            const Seg& q = s[j];
            float dx = q.bx - q.ax, dy = q.by - q.ay;
            float len2 = dx * dx + dy * dy;
            float t = ((p.x - q.ax) * dx + (p.y - q.ay) * dy) / len2;
            t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
            float cx = q.ax + t * dx, cy = q.ay + t * dy;
            float nx = p.x - cx, ny = p.y - cy;
            float d2 = nx * nx + ny * ny;
            if (d2 < p.r * p.r && d2 > 1e-12f) {
                float d = __builtin_sqrtf(d2);
                nx /= d;
                ny /= d;
                float pen = p.r - d;
                p.x += nx * pen;
                p.y += ny * pen;
                float vn = p.vx * nx + p.vy * ny;
                if (vn < 0.f) {
                    p.vx -= (1.f + e) * vn * nx;
                    p.vy -= (1.f + e) * vn * ny;
                }
            }
        }
    }
}
