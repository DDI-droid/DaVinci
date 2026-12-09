// Test shader: float results fast math would change, so every backend must compile shaders with it off.
StructuredBuffer<float4> inputs;
RWStructuredBuffer<float4> results;

[shader("compute")]
[numthreads(1, 1, 1)]
void ieee_compute(uint3 id : SV_DispatchThreadID) {
    float nan = inputs[0].x;
    float overflow = inputs[0].y * 2.0;
    results[0] = float4(isnan(nan) ? 1.0 : 0.0, isinf(overflow) ? 1.0 : 0.0, 0.0, 0.0);
}
