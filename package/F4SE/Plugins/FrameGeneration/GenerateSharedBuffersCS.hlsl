Texture2D<float4> InputTexturePreAlpha : register(t0);
Texture2D<float4> InputTextureAfterAlpha : register(t1);
Texture2D<float2> InputMotionVectors : register(t2);
Texture2D<float> InputDepth : register(t3);
Texture2D<float> PreviousEmission : register(t4);

RWTexture2D<float2> OutputMotionVectors : register(u0);
RWTexture2D<float> OutputDepth : register(u1);
RWTexture2D<unorm float> FirstPersonAlpha : register(u2);

cbuffer DLSSAlphaConstants : register(b0)
{
	float2 PreviousSampleOffset;
	float HasHistory;
};

bool Emissive(float3 before, float3 after)
{
	// Remove light transmitted by a tinted pane before testing for added light.
	const float transmission = saturate(dot(after, before) / max(dot(before, before), 1e-7));
	const float3 added = after - transmission * before;
	const float peak = max(after.r, max(after.g, after.b));
	return max(added.r, max(added.g, added.b)) > max(0.008, 0.04 * peak);
}

void Patch(uint2 pixel, bool guides, bool warp)
{
	uint width;
	uint height;
	InputTexturePreAlpha.GetDimensions(width, height);
	if (pixel.x >= width || pixel.y >= height) {
		return;
	}

	const float4 colorPre = InputTexturePreAlpha[pixel];
	const float4 colorPost = InputTextureAfterAlpha[pixel];
	if (warp) {
		const float3 before = colorPre.rgb;
		const float3 after = colorPost.rgb;
		FirstPersonAlpha[pixel] = Emissive(before, after) ? 1.0 : any(before != after) ? 0.5 : 0.0;
	}
	if (!guides) return;

	float depth = InputDepth[pixel];
	const float4 delta = abs(colorPost - colorPre);
	const float rgbDelta = max(delta.r, max(delta.g, delta.b));
	const float lumaDelta = dot(delta.rgb, float3(0.2126, 0.7152, 0.0722));
	float mask = 1.0 - saturate(max(max(rgbDelta * 8.0, lumaDelta * 16.0), delta.a * 1000.0));

	OutputMotionVectors[pixel] = lerp(0.0, InputMotionVectors[pixel], mask);
	OutputDepth[pixel] = lerp(min(depth, 0.1), depth, mask);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) { Patch(id.xy, true, false); }

[numthreads(8, 8, 1)]
void WithWarp(uint3 id : SV_DispatchThreadID) { Patch(id.xy, true, true); }

[numthreads(8, 8, 1)]
void WarpOnly(uint3 id : SV_DispatchThreadID) { Patch(id.xy, false, true); }

uint AlphaKind(int2 p)
{
	const float3 before = InputTexturePreAlpha[p].rgb;
	const float3 after = InputTextureAfterAlpha[p].rgb;
	return Emissive(before, after) ? 2 : any(before != after) ? 1 : 0;
}

bool IsolatedLight(int2 p, int radius)
{
	// Only accept compact light on a transparent surface. Require the pane
	// in at least two directions and reject large glows crossing the probes.
	bool light = AlphaKind(p) == 2;
	[branch] if (light) {
		const int2 dx = int2(radius, 0);
		const int2 dy = dx.yx;
		const uint4 ring = uint4(AlphaKind(p - dx), AlphaKind(p + dx), AlphaKind(p - dy), AlphaKind(p + dy));
		const uint4 corners = uint4(AlphaKind(p - dx - dy), AlphaKind(p - dx + dy), AlphaKind(p + dx - dy), AlphaKind(p + dx + dy));
		light = all(max(ring, corners) <= 1) && ring.x + ring.y + ring.z + ring.w >= 2;
	}
	return light;
}

bool PreviousLightNear(int2 p, bool full)
{
	// Integer texture reads outside the tile return zero.
	float peak = 0.0;
	[unroll] for (int y = -2; y <= 2; ++y)
		[unroll] for (int x = -2; x <= 2; ++x)
			if (full || x*x + y*y <= 5) peak = max(peak, PreviousEmission[p + int2(x, y)]);
	return peak > 0.5;
}

bool StableLightNear(int2 p, int radius)
{
	// Allow two texels of history footprint and two of sample movement.
	// Do not discard scenery for a flash that vanished or a moving particle.
	[loop] for (int y = -4; y <= 4; ++y) {
		[loop] for (int x = -4; x <= 4; ++x) {
			const int2 q = p + int2(x, y);
			[branch] if (IsolatedLight(q, radius)) {
				if (PreviousLightNear(int2(round(q + PreviousSampleOffset)), true)) return true;
			}
		}
	}
	return false;
}

[numthreads(8, 8, 1)]
void DLSSMotion(uint3 id : SV_DispatchThreadID)
{
	uint2 tile, size;
	InputTexturePreAlpha.GetDimensions(tile.x, tile.y);
	if (any(id.xy >= tile)) return;
	InputMotionVectors.GetDimensions(size.x, size.y);
	const int2 p = id.xy;
	const uint2 pixel = id.xy + (size - tile) / 2;
	// Probe at approximately one percent of the render height at all quality levels.
	const int radius = int(max(2u, (size.y + 48u) / 96u));
	const bool light = IsolatedLight(p, radius);
	FirstPersonAlpha[p] = light ? 1.0 : 0.0;
	float2 mv = InputMotionVectors[pixel];
	const float2 motion = mv * size;
	if (HasHistory) {
		bool stable = false;
		[branch] if (light) stable = PreviousLightNear(int2(round(p + PreviousSampleOffset)), true);
		if (stable) {
			mv = 0.0;
		} else if (InputDepth[pixel] > 0.1 && dot(motion, motion) > 0.25 && all(abs(motion) < float2(tile))) {
			const int2 previous = int2(round(p + motion + PreviousSampleOffset));
			[branch] if (PreviousLightNear(previous, false)) {
				// This world pixel would fetch a foreground light from history.
				// Project it outside the viewport for this one SR evaluation.
				if (StableLightNear(int2(round(p + motion)), radius)) mv = float2(1.0, 0.0);
			}
		}
	}
	OutputMotionVectors[p] = mv;
}
