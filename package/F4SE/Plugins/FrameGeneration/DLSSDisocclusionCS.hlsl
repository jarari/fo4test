// Standard device depth (far = 1), current-to-previous UV motion without jitter.
// Correct the resolved color only. Keep DLSS, NR, frame generation and warp inputs intact.
Texture2D<float2> Motion : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<uint> Previous : register(t2);
Texture2D<float4> Color : register(t3);
RWTexture2D<float4> Resolved : register(u0);
RWTexture2D<uint> Current : register(u1);

cbuffer Reprojection : register(b0)
{
	float2 SampleOffset;
	float2 PreviousSampleOffset;
	uint HasHistory;
};

// Store 1 - depth as FP16 to retain separation near the far plane. An unsigned
// min/max then selects a surface together with its half-pixel velocity.
uint Pack(float proximity, float2 velocity)
{
	const uint2 v = uint2(round(clamp(velocity * 2.0, -127.0, 127.0)) + 128.0);
	// Non-negative proximity uses only 15 bits. Reserve bit 0 for a single
	// follow-up frame without allocating a second mask.
	return (f32tof16(proximity) << 17) | (v.y << 9) | (v.x << 1);
}

float2 Velocity(uint packed)
{
	return (float2((packed >> 1) & 255, (packed >> 9) & 255) - 128.0) * 0.5;
}

float3 Reconstruct(int2 p, float2 delta)
{
	const int2 side = int2(sign(delta));
	const float2 f = abs(delta);
	return lerp(lerp(Color[p].rgb, Color[p + int2(side.x, 0)].rgb, f.x),
		lerp(Color[p + int2(0, side.y)].rgb, Color[p + side].rgb, f.x), f.y);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size;
	Depth.GetDimensions(size.x, size.y);
	if (any(id.xy >= size)) return;
	const int2 p = id.xy;
	const float2 velocity = Motion[p] * size;
	const float proximity = 1.0 - Depth[p];
	const bool valid = proximity >= 0.0 && proximity <= 1.0 && all(abs(velocity) < float2(size));
	const uint packed = valid ? Pack(proximity, velocity) : 0;
	Current[p] = packed;
	if (!HasHistory || !valid) return;

	const int2 q = int2(round(p + velocity + (PreviousSampleOffset - SampleOffset)));
	if (any(min(p, q) < 1) || any(max(p, q) + 1 >= int2(size))) return;

	const uint center = Previous[q];
	uint nearest = center, farthest = center;
	[unroll] for (int y = -1; y <= 1; ++y) {
		[unroll] for (int x = -1; x <= 1; ++x) {
			if (!x && !y) continue;
			const uint old = Previous.Load(int3(q, 0), int2(x, y));
			nearest = max(nearest, old);
			farthest = min(farthest, old);
		}
	}
	// Compare the layers in the old footprint as well. A change in pan speed
	// can look like relative motion between frames even during a pure rotation.
	const float separation = 1.35;
	const float prior = f16tof32(nearest >> 17);
	const float2 relative = clamp(velocity, -63.5, 63.5) - Velocity(nearest);
	const float speedSq = dot(relative, relative);
	const float2 layers = Velocity(farthest) - Velocity(nearest);
	const bool exposed = prior > separation * proximity && speedSq > 1.0 &&
		(prior <= separation * f16tof32(farthest >> 17) || dot(layers, layers) >= 1.0);
	const float oldProximity = f16tof32(center >> 17);
	// A one-frame clamp can leave a delayed trace on the next frame.
	// Follow the same surface once and only use the wider neighborhood bounds.
	const bool follow = (center & 1u) != 0 &&
		max(oldProximity, proximity) <= separation * min(oldProximity, proximity);
	[branch] if (!farthest || !(exposed || follow)) return;

	// Preserve current silhouettes. The previous occluder must have cleared
	// the whole current reconstruction footprint, not just its center.
	float closest = proximity;
	float2 spread = 0;
	[unroll] for (int j = -1; j <= 1; ++j) {
		[unroll] for (int i = -1; i <= 1; ++i) {
			closest = max(closest, 1.0 - Depth.Load(int3(p, 0), int2(i, j)));
			const float2 other = Motion.Load(int3(p, 0), int2(i, j)) * size;
			spread = max(spread, abs(velocity - other));
		}
	}
	const bool fresh = exposed && prior > separation * closest;
	[branch] if ((!fresh && (!follow || closest > separation * proximity)) || any(spread > 1.0)) return;

	// A screen-stable transparent detail can inherit the moving surface's depth.
	// Check opposite corners so a single nearby edge does not veto the background.
	[branch] if (dot(velocity, velocity) < 0.25) {
		// Scale the footprint with input resolution so it also reaches outside
		// a small fixed detail at native resolution.
		const int r = max(2, int((size.y + 255) / 256));
		if (any(p < r) || any(p + r >= int2(size))) return;
		const float2 a = abs(Motion[p + int2(-r, -r)] * size - velocity);
		const float2 b = abs(Motion[p + int2( r,  r)] * size - velocity);
		const float2 c = abs(Motion[p + int2( r, -r)] * size - velocity);
		const float2 d = abs(Motion[p + int2(-r,  r)] * size - velocity);
		if (any(max(min(a, b), min(c, d)) > 1.0)) return;
	}

	float3 lo = Color[p].rgb, hi = lo;
	[unroll] for (int b = -1; b <= 1; ++b) {
		[unroll] for (int a = -1; a <= 1; ++a) {
			const float3 c = Color.Load(int3(p, 0), int2(a, b)).rgb;
			lo = min(lo, c);
			hi = max(hi, c);
		}
	}
	// Only a new exposure renews the flag. No recursive temporal filter.
	if (fresh) Current[p] = packed | 1u;

	// Tighten toward a jitter-corrected spatial estimate when the old center
	// itself was occluded and moving.
	const bool covered = oldProximity > separation * closest;
	const float confidence = fresh ? saturate((speedSq - 1.0) * 0.25) * (covered ? 1.0 : 0.5) : 0;
	const float3 slack = 0.005 * (1.0 + abs(hi)) + 0.025 * (hi - lo);

	// Map each jittered input footprint to a disjoint interval of output pixels.
	uint2 display;
	Resolved.GetDimensions(display.x, display.y);
	const float2 scale = float2(display) / size;
	const int2 start = max(int2(ceil((p - SampleOffset) * scale - 0.5)), 0);
	const int2 stop = min(int2(ceil((p + 1 - SampleOffset) * scale - 0.5)), int2(display));
	for (int v = start.y; v < stop.y; ++v) {
		for (int u = start.x; u < stop.x; ++u) {
			const int2 dst = int2(u, v);
			const float4 original = Resolved[dst];
			const float3 spatial = Reconstruct(p, (dst + 0.5) / scale - 0.5 + SampleOffset - p);
			const float3 color = clamp(original.rgb, lerp(lo, spatial, confidence) - slack, lerp(hi, spatial, confidence) + slack);
			if (any(original.rgb != color)) Resolved[dst] = float4(color, original.a);
		}
	}
}
