// XPTemporal - temporal anti-aliasing for X-Plane 12 (ReShade effect)
//
// Needs the XPTemporal X-Plane plugin. The plugin jitters the 3D projection by a
// sub-pixel Halton offset every frame and writes the camera reprojection data
// into a small pixel strip in the bottom-left corner. This effect decodes it,
// builds per-pixel motion vectors from the depth buffer, and accumulates a
// jitter-aware history. Without the plugin the effect passes the image through.

#include "ReShade.fxh"

// ------------------------------------------------------------------ UI
uniform int DebugView <
	ui_type = "combo";
	ui_label = "Debug view";
	ui_items = "Off\0Motion vectors\0Hypothesis (red=world, green=aircraft, blue=moving part)\0Reprojection check\0History confidence\0Data link status\0Raw depth\0TAA off (input image)\0Moving parts (yellow=box, orange=geometry)\0Hypothesis errors (R=world x50, G=aircraft x50, B=in aircraft box)\0UI mask check (|screen - scene| x50; left raw, right sRGB)\0Propeller disc mask (magenta)\0";
> = 0;

uniform int SettingsSource <
	ui_type = "combo"; ui_label = "Settings from";
	ui_items = "X-Plane (Plugins > XPTemporal > Settings)\0These ReShade sliders\0";
	ui_tooltip = "Normally the in-sim settings window controls the effect. Choose the second entry to tune with the sliders below.";
> = 0;

uniform int HistoryFilter <
	ui_type = "combo"; ui_label = "History filter (ReShade sliders only)";
	ui_items = "Catmull-Rom (sharper)\0Bilinear (faster)\0";
> = 0;

uniform float BlendMin <
	ui_type = "slider"; ui_min = 0.02; ui_max = 0.5; ui_step = 0.01;
	ui_label = "History blend (still)";
	ui_tooltip = "Weight of the new frame when the camera is still. Lower = smoother, more stable, slower to react.";
> = 0.08;

uniform float BlendMotion <
	ui_type = "slider"; ui_min = 0.02; ui_max = 1.0; ui_step = 0.01;
	ui_label = "History blend (fast motion)";
	ui_tooltip = "Weight of the new frame at high screen motion. Higher = less smearing, more aliasing in motion.";
> = 0.25;

uniform float ClipGamma <
	ui_type = "slider"; ui_min = 0.5; ui_max = 2.5; ui_step = 0.05;
	ui_label = "Neighbourhood clip size";
	ui_tooltip = "Variance clipping box size. Lower = less ghosting, more flicker.";
> = 1.0;

uniform float Sharpen <
	ui_type = "slider"; ui_min = 0.0; ui_max = 1.0; ui_step = 0.01;
	ui_label = "Sharpening";
> = 0.25;

uniform bool PropFix <
	ui_label = "Propeller: accumulate behind the disc";
	ui_tooltip = "A spinning propeller changes every frame, which made the TAA (and DLSS) throw away the history behind it.\nInside the propeller disc the history is kept instead: the scenery behind stays anti-aliased and the blades blend into a smooth disc.";
> = true;
uniform float PropBlend <
	ui_type = "slider"; ui_min = 0.03; ui_max = 0.5;
	ui_label = "Propeller: new-frame weight";
	ui_tooltip = "Share of the current frame inside the propeller disc (lower = smoother disc, more smearing when the view moves).";
> = 0.12;
uniform float PropClip <
	ui_type = "slider"; ui_min = 0.0; ui_max = 0.2; ui_step = 0.005;
	ui_label = "Propeller: history tolerance";
	ui_tooltip = "How far (share of the local brightness) the kept history may differ from the current frame inside the propeller disc.\nHigher = smoother disc, lower = less smearing of things that slide past it (window glass when the head moves).";
> = 0.05;

uniform bool UIProtect <
	ui_label = "Protect 2D UI from ghosting";
	ui_tooltip = "Pixels that stay identical on screen while the 3D scene moves under them (menus, popups) skip the history.";
> = true;

uniform int FlipY <
	ui_type = "combo"; ui_label = "Screen Y convention (advanced)";
	ui_items = "NDC +Y up (default)\0NDC +Y down\0";
> = 0;

uniform int DepthConvention <
	ui_type = "combo"; ui_label = "Depth convention (advanced)";
	ui_items = "Z 0..1 (Vulkan)\0Z -1..1 (OpenGL)\0";
> = 0;

uniform float ReconJitterSign <
	ui_type = "slider"; ui_min = -1.0; ui_max = 1.0; ui_step = 1.0;
	ui_label = "Jitter sign in reconstruction (advanced)";
	ui_tooltip = "Direction in which the current frame's sub-pixel offset is undone. 0 = ignore jitter.\n-1 is correct (measured 2026-12-02: +1 left most of the jitter in the image).";
> = -1.0;

uniform int DisoccMode <
	ui_type = "combo"; ui_label = "Disocclusion depth test (advanced)";
	ui_items = "Raw previous depth (old)\0Dilated previous depth\0";
> = 1;

uniform int DepthSource <
	ui_type = "combo"; ui_label = "Depth source (advanced)";
	ui_items = "XPTemporal add-on (recommended)\0ReShade generic depth\0";
	ui_tooltip = "X-Plane 12 uses several depth buffers per frame; ReShade's automatic pick can read a half-discarded one.";
> = 0;

uniform int DataSource <
	ui_type = "combo"; ui_label = "Data source (advanced)";
	ui_items = "Auto (add-on, else pixel strip)\0Pixel strip only\0";
	ui_tooltip = "The plugin hands the per-frame camera data to the XPTemporal add-on directly. The pixel strip is the fallback when the add-on is not loaded.";
> = 0;

// Filled every frame by the XPTemporal add-on (plugin -> add-on -> effect), no pixels needed.
uniform float4 XPTPayload[256] < hidden = true; >;
uniform int XPTPayloadCount < hidden = true; > = 0;

uniform int StripPosition <
	ui_type = "combo"; ui_label = "Data strip position (advanced)";
	ui_items = "Auto\0Bottom\0Top\0";
> = 0;

// ------------------------------------------------------------------ constants
// Data strip v3 (see the plugin): rows of CELL px cells stacked up from the bottom edge,
// each row = magic + 16-level grey ramp + 3 cells per float.
#define CELL 3
#define FIRST_PAYLOAD_CELL 18
#define FLOATS_PER_ROW ((BUFFER_WIDTH / CELL - FIRST_PAYLOAD_CELL) / 3)
#define HEADER_FLOATS 208
#define PAYLOAD_VERSION 3.0
#define SETTINGS_MARKER 12345.0
#define PART_FLOATS 64
#define MAX_PARTS 12
#define N_FLOATS_MAX (HEADER_FLOATS + PART_FLOATS * MAX_PARTS)
#define DATA_W 1024
#define HDR_TEXEL (DATA_W - 1)

// ------------------------------------------------------------------ textures
texture texXPTData   { Width = DATA_W; Height = 1; Format = RG32F; };
sampler sXPTData     { Texture = texXPTData; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
texture texXPTValid  { Width = 1; Height = 1; Format = RG32F; }; // x = data link ok, y = depth buffer available
sampler sXPTValid    { Texture = texXPTValid; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };

texture texXPTMotion { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA32F; };
sampler sXPTMotion   { Texture = texXPTMotion; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };

texture texXPTHypErr { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA16F; }; // debug: ew, ea, in aircraft box
sampler sXPTHypErr   { Texture = texXPTHypErr; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };

texture texXPTResolve { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA16F; };
sampler sXPTResolve   { Texture = texXPTResolve; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };

texture texXPTHistory { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA16F; };
sampler sXPTHistory   { Texture = texXPTHistory; MagFilter = LINEAR; MinFilter = LINEAR; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

texture texXPTPrevDepth { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = R32F; };
sampler sXPTPrevDepth   { Texture = texXPTPrevDepth; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; AddressU = CLAMP; AddressV = CLAMP; };

texture texXPTPrevRaw { Width = BUFFER_WIDTH; Height = BUFFER_HEIGHT; Format = RGBA8; };
sampler sXPTPrevRaw   { Texture = texXPTPrevRaw; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };

sampler sBackPoint { Texture = ReShade::BackBufferTex; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
sampler sDepthPoint { Texture = ReShade::DepthBufferTex; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
// Depth copied by the XPTemporal add-on at a well-defined point of X-Plane's frame.
texture texXPTDepthAddon : XPT_DEPTH;
sampler sXPTDepthAddon { Texture = texXPTDepthAddon; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
// X-Plane's finished 3D image before any UI (copied by the add-on after X-Plane's FSR pass).
texture texXPTScene : XPT_SCENE;
sampler sXPTScene { Texture = texXPTScene; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
uniform int XPTSceneValid < hidden = true; > = 0;
// The image X-Plane draws its UI over. Same as texXPTScene, except with dynamic resolution, where the
// add-on / engine stretches X-Plane's corner over its output before the UI (no magenta under windows).
// The UI mask compares the screen against this one.
texture texXPTSceneUI : XPT_SCENEUI;
sampler sXPTSceneUI { Texture = texXPTSceneUI; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
float3 FetchUnderUi(int2 p) { return tex2Dfetch(sXPTSceneUI, p).rgb; }
// Dynamic resolution: X-Plane draws its 3D image into the top-left XPTSceneSize corner of
// full-size buffers (0 = the whole image is valid). The TAA input is then scaled up from that
// corner; the UI mask still compares pixel by pixel (the screen shows the same corner).
uniform int2 XPTSceneSize < hidden = true; > = int2(0, 0);
sampler sXPTSceneLin { Texture = texXPTScene; MagFilter = LINEAR; MinFilter = LINEAR; MipFilter = POINT; };
// DLAA (NVIDIA DLSS at native resolution), evaluated by the add-on after this technique.
texture texXPTDlss : XPT_DLSS;
sampler sXPTDlss { Texture = texXPTDlss; MagFilter = POINT; MinFilter = POINT; MipFilter = POINT; };
uniform int XPTDlaaActive < hidden = true; > = 0;
// DLSS upscaling (X-Plane's "Rendering Resolution" below native), set by the add-on:
// XPTMvSize = X-Plane's 3D render size while DLSS upscales (0 = off). Then the Motion pass works
// in render pixels and fills only the top-left XPTMvSize region of texXPTMotion, and the
// previous-depth texture uses the same layout. XPTDepthSize = size of the add-on's depth copy.
uniform int2 XPTMvSize < hidden = true; > = int2(0, 0);
uniform int2 XPTDepthSize < hidden = true; > = int2(0, 0);
bool MvLowRes() { return XPTMvSize.x > 0 && XPTMvSize.y > 0; }
int2 MvSize() { return MvLowRes() ? XPTMvSize : int2(BUFFER_WIDTH, BUFFER_HEIGHT); }
float3 LinearToSrgb(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }

// ------------------------------------------------------------------ data link
// Back buffer (= final image incl. UI). Only the data-strip decoder and the final UI mask use it.
float3 FetchBB(int2 p) { return tex2Dfetch(sBackPoint, p).rgb; }
// The scene the TAA works on: X-Plane's image before any UI when the add-on captured it this
// frame (sRGB-encoded like the back buffer), else the back buffer itself.
float3 FetchRaw(int2 p)
{
	if (!XPTSceneValid) return FetchBB(p);
	if (XPTSceneSize.x > 0 && XPTSceneSize.y > 0 && (XPTSceneSize.x < BUFFER_WIDTH || XPTSceneSize.y < BUFFER_HEIGHT))
	{
		// keep off the corner's last row / column (X-Plane's filters blend in what lies outside)
		float2 q = (float2(p) + 0.5) * float2(XPTSceneSize) / float2(BUFFER_WIDTH, BUFFER_HEIGHT);
		q = clamp(q, 0.5, float2(XPTSceneSize) - 1.5);
		return LinearToSrgb(tex2Dlod(sXPTSceneLin, float4(q / float2(BUFFER_WIDTH, BUFFER_HEIGHT), 0, 0)).rgb);
	}
	return LinearToSrgb(tex2Dfetch(sXPTScene, p).rgb);
}

bool MagicAt(int y)
{
	float3 a = FetchBB(int2(1, y));
	float3 b = FetchBB(int2(4, y));
	return a.r > 0.8 && a.g < 0.2 && a.b > 0.8 && b.r < 0.2 && b.g > 0.8 && b.b < 0.2;
}

// Nearest calibration level (cells 2..17 hold grey n*17) for one channel.
uint DecodeNibble(float v, int y, int ch)
{
	uint best = 0;
	float bestErr = 1e9;
	[loop] for (int n = 0; n < 16; ++n)
	{
		float c = FetchBB(int2((2 + n) * CELL + 1, y))[ch];
		float e = abs(c - v);
		if (e < bestErr) { bestErr = e; best = (uint)n; }
	}
	return best;
}

// texel i < N_FLOATS_MAX : (float value, ok)     texel HDR_TEXEL : (row 0 y, found)
float2 PS_Decode(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
	int i = (int)vpos.x;
	if (DataSource == 0 && XPTPayloadCount > 0)
	{
		// direct data from the add-on; HDR_TEXEL.y = 0 means "no strip to hide"
		if (i == HDR_TEXEL) return float2(0.0, 0.0);
		if (i >= XPTPayloadCount || i >= 1024) return float2(0.0, 0.0);
		return float2(XPTPayload[i / 4][i % 4], 1.0);
	}
	int yBottom = BUFFER_HEIGHT - 2, yTop = 1;
	bool foundBottom = (StripPosition != 2) && MagicAt(yBottom);
	bool foundTop = (StripPosition != 1) && !foundBottom && MagicAt(yTop);
	int y0 = foundBottom ? yBottom : yTop;
	bool found = foundBottom || foundTop;

	if (i == HDR_TEXEL) return float2(y0, found ? 1.0 : 0.0);
	if (i >= N_FLOATS_MAX || !found) return float2(0.0, 0.0);

	int row = i / FLOATS_PER_ROW;
	int col = i - row * FLOATS_PER_ROW;
	int y = foundBottom ? y0 - row * CELL : y0 + row * CELL;
	if (row > 0 && !MagicAt(y)) return float2(0.0, 0.0);

	uint bits = 0;
	uint x = 0;
	uint chk = 0;
	[loop] for (int k = 0; k < 9; ++k)
	{
		int cell = FIRST_PAYLOAD_CELL + 3 * col + k / 3;
		int ch = k % 3;
		float v = FetchBB(int2(cell * CELL + 1, y))[ch];
		uint n = DecodeNibble(v, y, ch);
		if (k < 8) { bits |= n << (4 * k); x ^= n; }
		else chk = n;
	}
	return float2(asfloat(bits), (x == chk) ? 1.0 : 0.0);
}

float GetData(int i) { return tex2Dfetch(sXPTData, int2(i, 0)).x; }
bool DataOk(int i) { return tex2Dfetch(sXPTData, int2(i, 0)).y > 0.5; }

float4x4 GetMatrix(int first) // payload is column-major
{
	float4x4 m;
	[unroll] for (int c = 0; c < 4; ++c)
		[unroll] for (int r = 0; r < 4; ++r)
			m[r][c] = GetData(first + c * 4 + r);
	return m;
}

float RawDepth(int2 p)
{
	if (DepthSource == 0)
	{
		// The add-on's depth may be smaller than the screen (X-Plane rendering below native).
		// In render-pixel mode (MvLowRes) p already is a render pixel; else map screen -> depth pixel.
		int2 ds = (XPTDepthSize.x > 0 && XPTDepthSize.y > 0) ? XPTDepthSize : int2(BUFFER_WIDTH, BUFFER_HEIGHT);
		if (!MvLowRes() && any(ds != int2(BUFFER_WIDTH, BUFFER_HEIGHT)))
			p = int2((float2(p) + 0.5) * float2(ds) / float2(BUFFER_WIDTH, BUFFER_HEIGHT));
		p = clamp(p, int2(0, 0), ds - 1);
		return tex2Dfetch(sXPTDepthAddon, p).x;
	}
	p = clamp(p, int2(0, 0), int2(BUFFER_WIDTH - 1, BUFFER_HEIGHT - 1));
	return tex2Dfetch(sDepthPoint, p).x;
}

float2 PS_Validate(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
	// Depth available? ReShade gives an empty (constant) depth buffer when it has no
	// access to the game's depth (e.g. add-ons disabled by its network-activity check).
	float dmin = 1e9, dmax = -1e9;
	[loop] for (int y = 1; y < 8; ++y)
		[loop] for (int x = 1; x < 8; ++x)
		{
			float d = RawDepth(int2(x * BUFFER_WIDTH / 8, y * BUFFER_HEIGHT / 8));
			dmin = min(dmin, d); dmax = max(dmax, d);
		}
	float depthOk = (dmax - dmin) > 1e-7 ? 1.0 : 0.0;

	float2 hdr = tex2Dfetch(sXPTData, int2(HDR_TEXEL, 0)).xy;
	bool direct = DataSource == 0 && XPTPayloadCount > 0;
	if (!direct && hdr.y < 0.5) return float2(0.0, depthOk);
	[loop] for (int i = 0; i < HEADER_FLOATS; ++i) if (!DataOk(i)) return float2(0.0, depthOk);
	if (abs(GetData(0) - PAYLOAD_VERSION) > 1e-6) return float2(0.0, depthOk);
	int nParts = (int)GetData(40);
	if (nParts < 0 || nParts > MAX_PARTS) return float2(0.0, depthOk);
	[loop] for (int j = HEADER_FLOATS; j < HEADER_FLOATS + PART_FLOATS * nParts; ++j) if (!DataOk(j)) return float2(0.0, depthOk);
	return float2(1.0, depthOk);
}

bool LinkValid() { return tex2Dfetch(sXPTValid, int2(0, 0)).x > 0.5; }
bool DepthAvailable() { return tex2Dfetch(sXPTValid, int2(0, 0)).y > 0.5; }

uint GetFlags() { return (uint)GetData(2); }

// ------------------------------------------------------------------ settings
// In-sim settings travel in the payload header [196..202]; the marker guards against
// zero-filled or older payloads (which would otherwise freeze the history with blend 0).
bool InSimSettings() { return SettingsSource == 0 && LinkValid() && abs(GetData(196) - SETTINGS_MARKER) < 0.5; }
bool TaaOn()        { return !InSimSettings() || GetData(197) > 0.5; }
int  QualityLevel() { return InSimSettings() ? clamp((int)GetData(198), 0, 2) : (HistoryFilter == 1 ? 0 : 1); }
float SBlendMin()   { return InSimSettings() ? clamp(GetData(199), 0.01, 1.0) : BlendMin; }
float SBlendMotion(){ return InSimSettings() ? clamp(GetData(200), 0.01, 1.0) : BlendMotion; }
float SClipGamma()  { return InSimSettings() ? clamp(GetData(201), 0.25, 3.0) : ClipGamma; }
float SSharpen()    { return InSimSettings() ? clamp(GetData(202), 0.0, 1.0) : Sharpen; }

// Colour fetch that hides the data strip (replaces it with the row just outside it).
float3 FetchScene(int2 p)
{
	float2 hdr = tex2Dfetch(sXPTData, int2(HDR_TEXEL, 0)).xy;
	if (hdr.y > 0.5)
	{
		int rows = DataOk(41) ? clamp((int)GetData(41), 1, 8) : 1;
		int stripW = rows > 1 ? BUFFER_WIDTH : (FIRST_PAYLOAD_CELL + 3 * HEADER_FLOATS) * CELL;
		if (p.x < stripW)
		{
			int y = (int)hdr.x;
			if (y > BUFFER_HEIGHT / 2) p.y = min(p.y, BUFFER_HEIGHT - 1 - rows * CELL);
			else p.y = max(p.y, rows * CELL);
		}
	}
	return FetchRaw(clamp(p, int2(0, 0), int2(BUFFER_WIDTH - 1, BUFFER_HEIGHT - 1)));
}

// ------------------------------------------------------------------ helpers

// X-Plane reports an OpenGL-style infinite projection (ndc z in -1..1, near -1)
// but renders reversed-Z into a 0..1 buffer (near 1, sky 0): d = (1 - ndc) / 2.
float DepthToNdcZ(float d) { return DepthConvention == 0 ? 1.0 - 2.0 * d : (DepthConvention == 1 ? d : d * 2.0 - 1.0); }
float NdcZToDepth(float z) { return DepthConvention == 0 ? 0.5 - 0.5 * z : (DepthConvention == 1 ? z : z * 0.5 + 0.5); }

float2 UvToNdc(float2 uv) { return float2(uv.x * 2.0 - 1.0, FlipY == 0 ? 1.0 - uv.y * 2.0 : uv.y * 2.0 - 1.0); }
float2 NdcToUv(float2 ndc) { return float2(ndc.x * 0.5 + 0.5, FlipY == 0 ? 0.5 - ndc.y * 0.5 : ndc.y * 0.5 + 0.5); }

float3 RGBToYCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 YCoCgToRGB(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }

// Catmull-Rom history fetch using 5 bilinear taps.
float3 SampleHistoryCR(float2 uv)
{
	float2 texSize = float2(BUFFER_WIDTH, BUFFER_HEIGHT);
	float2 samplePos = uv * texSize;
	float2 texPos1 = floor(samplePos - 0.5) + 0.5;
	float2 f = samplePos - texPos1;
	float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	float2 w3 = f * f * (-0.5 + 0.5 * f);
	float2 w12 = w1 + w2;
	float2 offset12 = w2 / w12;
	float2 texPos0 = (texPos1 - 1.0) / texSize;
	float2 texPos3 = (texPos1 + 2.0) / texSize;
	float2 texPos12 = (texPos1 + offset12) / texSize;
	float3 r = 0;
	float wsum = 0;
	float w;
	w = w12.x * w0.y;  r += tex2Dlod(sXPTHistory, float4(texPos12.x, texPos0.y, 0, 0)).rgb * w; wsum += w;
	w = w0.x * w12.y;  r += tex2Dlod(sXPTHistory, float4(texPos0.x, texPos12.y, 0, 0)).rgb * w; wsum += w;
	w = w12.x * w12.y; r += tex2Dlod(sXPTHistory, float4(texPos12.x, texPos12.y, 0, 0)).rgb * w; wsum += w;
	w = w3.x * w12.y;  r += tex2Dlod(sXPTHistory, float4(texPos3.x, texPos12.y, 0, 0)).rgb * w; wsum += w;
	w = w12.x * w3.y;  r += tex2Dlod(sXPTHistory, float4(texPos12.x, texPos3.y, 0, 0)).rgb * w; wsum += w;
	return max(r / max(wsum, 1e-5), 0.0);
}

// ------------------------------------------------------------------ aircraft geometry
// Is this aircraft-space point on (or next to) the aircraft's geometry? Box [42..47] +
// 16x12x16 occupancy grid [64..191] (24 bits per float, bit = x + 16 * (y + 12 * z)),
// minus everything at ground level (ground plane in aircraft space [192..195]: n.xyz, d).
bool OnAircraft(float3 pAcf)
{
	float3 mn = float3(GetData(42), GetData(43), GetData(44));
	float3 mx = float3(GetData(45), GetData(46), GetData(47));
	if (any(pAcf < mn) || any(pAcf > mx)) return false;
	// within 10 cm of (or below) the ground plane under the aircraft [192..195]: ground, not aircraft
	if (dot(float3(GetData(192), GetData(193), GetData(194)), pAcf) + GetData(195) < 0.10) return false;
	int3 c = min(int3(saturate((pAcf - mn) / max(mx - mn, 1e-6)) * float3(16.0, 12.0, 16.0)), int3(15, 11, 15));
	int bit = c.x + 16 * (c.y + 12 * c.z);
	uint w = (uint)GetData(64 + bit / 24);
	return ((w >> (uint)(bit % 24)) & 1u) != 0u;
}

// number of moving-part blocks in the payload (also needed to find the propeller blocks)
int PartCount() { return clamp((int)GetData(40), 0, MAX_PARTS); }

// ------------------------------------------------------------------ propellers
// Depth at a screen pixel, whatever size the add-on's depth copy has.
float RawDepthScreen(int2 p)
{
	if (DepthSource != 0) return tex2Dfetch(sDepthPoint, clamp(p, int2(0, 0), int2(BUFFER_WIDTH - 1, BUFFER_HEIGHT - 1))).x;
	int2 ds = (XPTDepthSize.x > 0 && XPTDepthSize.y > 0) ? XPTDepthSize : int2(BUFFER_WIDTH, BUFFER_HEIGHT);
	int2 q = int2((float2(p) + 0.5) * float2(ds) / float2(BUFFER_WIDTH, BUFFER_HEIGHT));
	return tex2Dfetch(sXPTDepthAddon, clamp(q, int2(0, 0), ds - 1)).x;
}

// X-Plane draws a spinning propeller itself (not as an animated object) and not into the
// depth buffer. Its disc (hub, radius, axis from the plugin, after the moving parts) is found by
// intersecting the pixel's view ray with the disc plane, in front of the scene behind it.
// Returns 0 outside, 1 inside (soft edge).
float PropWeight(int2 pScr, float2 uvScr)
{
	if (!PropFix || !LinkValid()) return 0.0;
	int n = clamp((int)GetData(204), 0, 4);
	if (n == 0) return 0.0;
	float d = max(RawDepthScreen(pScr), 1e-7);
	float2 ndc = UvToNdc(uvScr);
	float4x4 Mi = GetMatrix(48);
	float4 a4 = mul(Mi, float4(ndc, DepthToNdcZ(1.0), 1.0));
	float4 b4 = mul(Mi, float4(ndc, DepthToNdcZ(d), 1.0));
	if (a4.w == 0.0 || b4.w == 0.0) return 0.0;
	float3 a = a4.xyz / a4.w;
	float3 b = b4.xyz / b4.w;
	int base = HEADER_FLOATS + PART_FLOATS * PartCount();
	float w = 0.0;
	[loop] for (int k = 0; k < n; ++k)
	{
		int o = base + 8 * k;
		float3 c = float3(GetData(o), GetData(o + 1), GetData(o + 2));
		float r = GetData(o + 3);
		float3 nr = float3(GetData(o + 4), GetData(o + 5), GetData(o + 6));
		float den = dot(b - a, nr);
		if (abs(den) < 1e-6) continue;
		float t = dot(c - a, nr) / den;
		if (t <= 0.0 || t >= 1.0) continue;
		float3 q = a + t * (b - a) - c;
		float rad = length(q - dot(q, nr) * nr);
		// the drawn blur ends a little inside the .acf disc radius (PA-18: best fit 0.94 r)
		w = max(w, 1.0 - smoothstep(r * 0.96, r * 1.05, rad));
	}
	return w;
}

// The propeller treatment fades out when the screen moves fast (px per frame): full up to 1 px,
// off from 9 px. There it would smear whatever slides past the disc.
float PropMotionFade(float motionPx) { return 1.0 - saturate((motionPx - 1.0) / 8.0); }

// ------------------------------------------------------------------ moving parts
// Part k's block starts at HEADER_FLOATS + PART_FLOATS * k:
//   +0 M (ndc -> previous clip)  +16 B (ndc -> part object space)  +32 box min  +35 box max
//   +38 flags (1 = no history)   +39 motion px   +40 occupancy grid (22 x 24 bits, 8x8x8 cells)

// 0 = outside the box, 1 = inside the box, 2 = on the part's (dilated) geometry
int PartHit(int k, float4 ndc)
{
	int b = HEADER_FLOATS + PART_FLOATS * k;
	float4 q = mul(GetMatrix(b + 16), ndc);
	if (q.w <= 0.0) return 0;
	float3 o = q.xyz / q.w;
	float3 mn = float3(GetData(b + 32), GetData(b + 33), GetData(b + 34));
	float3 mx = float3(GetData(b + 35), GetData(b + 36), GetData(b + 37));
	if (any(o < mn) || any(o > mx)) return 0;
	int3 c = min(int3(saturate((o - mn) / max(mx - mn, 1e-6)) * 8.0), 7);
	int bit = c.x + 8 * (c.y + 8 * c.z);
	uint w = (uint)GetData(b + 40 + bit / 24);
	return ((w >> (uint)(bit % 24)) & 1u) != 0u ? 2 : 1;
}

// ------------------------------------------------------------------ motion vectors
// out: xy = uv offset to previous frame (prevUv = uv + xy), z = depth mismatch (0 good),
//      w = 0 world / 1 aircraft / 2 + k moving part k / -1 no data
void PS_Motion(float4 vpos : SV_Position, float2 uv : TEXCOORD, out float4 outMv : SV_Target0, out float4 outDbg : SV_Target1)
{
	outDbg = 0;
	outMv = float4(0, 0, 1, -1);
	if (!LinkValid() || (GetFlags() & 16u) == 0u) return;
	if (!TaaOn() && DebugView == 0) return;

	int2 p = int2(vpos.xy);
	// render-pixel mode (DLSS upscaling): only the top-left render-size region is used,
	// uv is then relative to the render image
	int2 ms = MvSize();
	if (any(p >= ms)) return;
	uv = (float2(p) + 0.5) / float2(ms);
	// previous depth is stored in the same layout: render uv -> texture uv
	float2 pdScale = float2(ms) / float2(BUFFER_WIDTH, BUFFER_HEIGHT);

	if (!DepthAvailable())
	{
		// No depth: cockpit view -> follow the aircraft (exact for the panel and for head
		// rotation, scenery is left to the neighbourhood clamp); outside view -> scenery at infinity.
		bool isExt = (GetFlags() & 2u) != 0u;
		float4 ndc0 = float4(UvToNdc(uv), isExt ? 1.0 : 0.953, 1.0); // 0.953 ~ 1.5 m in front of the eye
		float4x4 M0 = GetMatrix(21);
		if (isExt) M0 = GetMatrix(5);
		float4 c0 = mul(M0, ndc0);
		float2 uv0 = NdcToUv(c0.xy / c0.w);
		if (c0.w <= 0.0) uv0 = uv;
		outMv = float4(uv0 - uv, 0.0, isExt ? 0.0 : 1.0);
		return;
	}

	// Front-most depth of the 3x3 neighbourhood (reversed Z: larger = closer)
	// so that edges get the motion of the foreground object.
	float d = RawDepth(p);
	int2 best = p;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			float dd = RawDepth(p + int2(x, y));
			if (dd > d) { d = dd; best = p + int2(x, y); }
		}
	float2 buv = (float2(best) + 0.5) / float2(ms);
	float4 ndc = float4(UvToNdc(buv), DepthToNdcZ(d), 1.0);

	float4x4 Mw = GetMatrix(5);
	float4x4 Ma = GetMatrix(21);

	float4 cw = mul(Mw, ndc);
	float4 ca = mul(Ma, ndc);
	float2 uvw = NdcToUv(cw.xy / cw.w) + (uv - buv);
	float2 uva = NdcToUv(ca.xy / ca.w) + (uv - buv);
	float dw = NdcZToDepth(cw.z / cw.w);
	float da = NdcZToDepth(ca.z / ca.w);

	float pw = tex2Dlod(sXPTPrevDepth, float4(uvw * pdScale, 0, 0)).x;
	float pa = tex2Dlod(sXPTPrevDepth, float4(uva * pdScale, 0, 0)).x;
	bool inw = all(uvw >= 0.0) && all(uvw <= 1.0) && cw.w > 0.0;
	bool ina = all(uva >= 0.0) && all(uva <= 1.0) && ca.w > 0.0;
	// relative depth error (reversed-Z depth is ~ 1/distance, so this is ~ relative distance error)
	float ew = inw ? abs(dw - pw) / max(max(dw, pw), 1e-7) : 10.0;
	float ea = ina ? abs(da - pa) / max(max(da, pa), 1e-7) : 10.0;
	if (d <= 0.0) { ew = 0.0; ea = 10.0; } // sky: world (rotation only)

	// Inside the aircraft's bounding box the aircraft hypothesis is preferred: when the
	// aircraft moves a little (engine vibration, taxi), cockpit points reprojected as
	// scenery land on the same surface and match the previous depth just as well.
	float4 pa4 = mul(GetMatrix(48), ndc);
	float3 pAcf = pa4.xyz / pa4.w;
	bool inAcfBox = pa4.w > 0.0 && OnAircraft(pAcf);
	// Outside the aircraft's geometry a pixel cannot be part of the aircraft (moving parts are
	// handled below). Without an aircraft model (box min > max) fall back to the depth test.
	bool haveModel = GetData(42) <= GetData(45);
	bool useAcf = inAcfBox ? (ea < ew * 1.5 + 0.003) : (!haveModel && ea < ew * 0.8);
	if (d <= 0.0) useAcf = false;
	float2 prevUv = useAcf ? uva : uvw;
	float err = useAcf ? ea : ew;
	float hyp = useAcf ? 1.0 : 0.0;

	// Moving aircraft parts (stick, levers, ...). A pixel that lies on a part's geometry
	// (box + occupancy grid) takes the part's motion unless that clearly contradicts the
	// previous depth. The preference matters when a part slides along its own surface:
	// then the static hypothesis also matches the previous depth, but is wrong.
	int nParts = PartCount();
	[loop] for (int k = 0; k < nParts; ++k)
	{
		if (PartHit(k, ndc) != 2) continue;
		int b = HEADER_FLOATS + PART_FLOATS * k;
		if (((uint)GetData(b + 38) & 1u) != 0u) { outMv = float4(0, 0, 1, -1); return; } // too fast: no history
		float4 cp = mul(GetMatrix(b), ndc);
		float2 uvp = NdcToUv(cp.xy / cp.w) + (uv - buv);
		float dp = NdcZToDepth(cp.z / cp.w);
		float pp = tex2Dlod(sXPTPrevDepth, float4(uvp * pdScale, 0, 0)).x;
		bool inp = all(uvp >= 0.0) && all(uvp <= 1.0) && cp.w > 0.0;
		float ep = inp ? abs(dp - pp) / max(max(dp, pp), 1e-7) : 10.0;
		if (ep < err * 1.5 + 0.003)
		{
			prevUv = uvp; err = ep; hyp = 2.0 + k;
		}
	}
	outDbg = float4(ew, ea, inAcfBox ? 1.0 : 0.0, d);
	outMv = float4(prevUv - uv, err, hyp);
}

// ------------------------------------------------------------------ resolve
float4 PS_Resolve(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
	int2 p = int2(vpos.xy);
	float3 center = FetchScene(p);
	if (!LinkValid()) return float4(center, 1.0);
	if (!TaaOn() && DebugView == 0) return float4(center, 0.0);

	// jitter of this frame in pixels (sample position offset from the pixel centre)
	float2 jit = float2(GetData(3), GetData(4)) * 0.5 * float2(BUFFER_WIDTH, BUFFER_HEIGHT);
	if (FlipY == 0) jit.y = -jit.y;
	jit *= ReconJitterSign;

	// neighbourhood statistics + jitter-aware reconstruction of the current frame
	float3 m1 = 0, m2 = 0;
	float3 recon = 0;
	float wsum = 0;
	float3 nmin = 1e9, nmax = -1e9;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
		{
			float3 c = RGBToYCoCg(FetchScene(p + int2(x, y)));
			m1 += c; m2 += c * c;
			nmin = min(nmin, c); nmax = max(nmax, c);
			// distance from our pixel centre to where that neighbour was actually sampled
			float2 dlt = float2(x, y) + jit;
			float w = exp(-2.29 * dot(dlt, dlt)); // ~Blackman-Harris width 1
			recon += c * w; wsum += w;
		}
	recon /= wsum;
	float3 mean = m1 / 9.0;
	float3 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
	float3 bmin = max(mean - SClipGamma() * sigma, nmin);
	float3 bmax = min(mean + SClipGamma() * sigma, nmax);

	// motion vectors are in render pixels while DLSS upscales (uv offsets are the same)
	int2 pm = MvLowRes() ? int2((float2(p) + 0.5) * float2(MvSize()) / float2(BUFFER_WIDTH, BUFFER_HEIGHT)) : p;
	float4 mv = tex2Dfetch(sXPTMotion, pm);
	float propW = PropWeight(p, uv);
	if (DebugView == 3)
	{
		// previous raw frame warped with the motion vectors vs current: should be ~black
		float3 prev = tex2Dlod(sXPTPrevRaw, float4(uv + mv.xy, 0, 0)).rgb;
		return float4(abs(prev - center) * 4.0, 0.0);
	}
	if (mv.w < -0.5 && propW < 0.5) return float4(YCoCgToRGB(recon), 0.0); // no history this frame

	float2 prevUv = uv + mv.xy;
	if (any(prevUv < 0.0) || any(prevUv > 1.0)) return float4(YCoCgToRGB(recon), 0.0);

	float3 hist = QualityLevel() == 0 ? RGBToYCoCg(max(tex2Dlod(sXPTHistory, float4(prevUv, 0, 0)).rgb, 0.0))
	                                  : RGBToYCoCg(SampleHistoryCR(prevUv));

	float motionPx = length(mv.xy * float2(BUFFER_WIDTH, BUFFER_HEIGHT));
	// the propeller treatment fades out when the view moves fast (head pan): there it would
	// smear whatever slides past the disc, and the normal motion handling hides the blades anyway
	float propM = propW * PropMotionFade(motionPx);

	// clip history towards the box centre
	float3 boxC = 0.5 * (bmax + bmin);
	// propeller disc: the blades change every frame, so a tight box would throw the history away.
	// A looser box there (PropClip, share of the local brightness) lets the soft blade variation
	// accumulate but still clips things that slide past the disc (window frame while panning).
	float3 boxE = 0.5 * (bmax - bmin) + 1e-4 + propM * PropClip * (0.2 + max(boxC.x, 0.0));
	float3 v = hist - boxC;
	float3 a = abs(v / boxE);
	float ma = max(a.x, max(a.y, a.z));
	float3 histC = ma > 1.0 ? boxC + v / ma : hist;

	float alpha = lerp(SBlendMin(), SBlendMotion(), saturate(motionPx / 16.0));
	// disocclusion: previous depth does not match the reprojected depth
	alpha = lerp(alpha, 1.0, saturate((mv.z - 0.02) * 10.0) * 0.6);
	alpha = lerp(alpha, PropBlend, propM);

	// 2D UI protection: identical to last frame at the same screen position while
	// the scene moves underneath -> screen-space static content, don't reproject.
	if (UIProtect && motionPx > 0.75 && propW < 0.5)
	{
		float3 prevRaw = tex2Dfetch(sXPTPrevRaw, p).rgb;
		float3 cur = FetchScene(p);
		if (all(abs(prevRaw - cur) < 1.5 / 255.0)) return float4(cur, 0.0);
	}

	// luminance weighting against flicker of bright edges
	float wc = alpha / (1.0 + recon.x);
	float wh = (1.0 - alpha) / (1.0 + histC.x);
	float3 res = (recon * wc + histC * wh) / (wc + wh);
	return float4(YCoCgToRGB(res), 1.0 - alpha);
}

// ------------------------------------------------------------------ store for next frame
void PS_Store(float4 vpos : SV_Position, float2 uv : TEXCOORD,
	out float4 hist : SV_Target0, out float depth : SV_Target1, out float4 raw : SV_Target2)
{
	int2 p = int2(vpos.xy);
	hist = tex2Dfetch(sXPTResolve, p);
	depth = RawDepth(p);
	// Same 3x3 front-most dilation as PS_Motion uses for the current frame, so that
	// depth edges compare like with like (and sub-pixel jitter of the edge is absorbed).
	if (DisoccMode == 1)
		[unroll] for (int y = -1; y <= 1; ++y)
			[unroll] for (int x = -1; x <= 1; ++x)
				depth = max(depth, RawDepth(p + int2(x, y)));
	raw = float4(FetchScene(p), 1.0);
}

// ------------------------------------------------------------------ output
float4 OutputCore(float4 vpos, float2 uv)
{
	int2 p = int2(vpos.xy);
	bool valid = LinkValid();

	if (DebugView == 5)
	{
		float3 c = FetchScene(p);
		if (vpos.y < 24 && vpos.x < 240) c = valid ? float3(0, 0.8, 0) : float3(0.9, 0, 0);
		// second bar: blue = depth buffer available, orange = no depth (fallback motion)
		if (vpos.y >= 24 && vpos.y < 40 && vpos.x < 240) c = DepthAvailable() ? float3(0.1, 0.3, 1.0) : float3(1.0, 0.5, 0.0);
		return float4(c, 1);
	}
	if (DebugView == 6) return float4(RawDepth(p).xxx * 10.0, 1);
	if (DebugView == 10)
	{
		float3 b = tex2Dfetch(sBackPoint, p).rgb;
		float3 sc = FetchUnderUi(p);
		float3 enc = vpos.x < BUFFER_WIDTH / 2 ? saturate(sc) : LinearToSrgb(sc);
		float3 c = saturate(abs(b - enc) * 50.0);
		if (vpos.y < 24 && vpos.x < 240) c = XPTSceneValid ? float3(0, 0.8, 0) : float3(0.9, 0, 0);
		return float4(c, 1);
	}
	if (DebugView == 7) return float4(FetchScene(p), 1);
	if (DebugView == 11) return float4(lerp(FetchScene(p), float3(1, 0, 1), PropWeight(p, uv) * 0.6), 1);
	if (!valid) return float4(tex2Dfetch(sBackPoint, p).rgb, 1);
	if (DebugView == 0 && !TaaOn()) return float4(FetchScene(p), 1); // anti-aliasing switched off in the sim

	float4 mv = tex2Dfetch(sXPTMotion, p);
	if (DebugView == 1)
	{
		float2 m = mv.xy * float2(BUFFER_WIDTH, BUFFER_HEIGHT);
		return float4(saturate(0.5 + m.x / 16.0), saturate(0.5 + m.y / 16.0), mv.w < -0.5 ? 1.0 : 0.5, 1);
	}
	if (DebugView == 2)
	{
		float3 h = mv.w < -0.5 ? float3(0, 0, 0) : (mv.w < 0.5 ? float3(1, 0, 0) : (mv.w < 1.5 ? float3(0, 1, 0) : float3(0, 0.4, 1)));
		return float4(h * 0.5 + FetchScene(p) * 0.5, 1);
	}
	if (DebugView == 8)
	{
		float3 c = FetchScene(p);
		float4 ndc = float4(UvToNdc(uv), DepthToNdcZ(RawDepth(p)), 1.0);
		int best = 0;
		[loop] for (int k = 0; k < PartCount(); ++k) best = max(best, PartHit(k, ndc));
		{
			float4 pa4 = mul(GetMatrix(48), ndc);
			float3 pAcf = pa4.xyz / pa4.w;
			bool inBox = pa4.w > 0.0 && OnAircraft(pAcf);
			if (inBox) c = lerp(c, float3(0, 1, 0), 0.25);
			if (vpos.y < 40 && vpos.x > 400 && vpos.x < 700) c = saturate(abs(pAcf) / 5.0); // aircraft-space position of this pixel
		}
		if (best == 1) c = lerp(c, float3(1, 1, 0), 0.35);
		if (best == 2) c = lerp(c, float3(1, 0.45, 0), 0.6);
		if (mv.w > 1.5) c = lerp(c, float3(0, 0.6, 1), 0.5);
		return float4(c, 1);
	}
	if (DebugView == 3) return float4(tex2Dfetch(sXPTResolve, p).rgb, 1);
	if (DebugView == 9) { float4 e = tex2Dfetch(sXPTHypErr, p); return float4(saturate(e.x * 50.0), saturate(e.y * 50.0), e.z * 0.5, 1); }
	if (DebugView == 4) return float4(tex2Dfetch(sXPTResolve, p).aaa, 1);

	// light contrast-adaptive sharpening of the resolved image
	float3 c = tex2Dfetch(sXPTResolve, p).rgb;
	float sharpen = SSharpen();
	if (sharpen > 0.0)
	{
		float3 n = tex2Dfetch(sXPTResolve, p + int2(0, -1)).rgb;
		float3 s = tex2Dfetch(sXPTResolve, p + int2(0, 1)).rgb;
		float3 e = tex2Dfetch(sXPTResolve, p + int2(1, 0)).rgb;
		float3 w = tex2Dfetch(sXPTResolve, p + int2(-1, 0)).rgb;
		float3 mn = min(c, min(min(n, s), min(e, w)));
		float3 mx = max(c, max(max(n, s), max(e, w)));
		float3 amp = saturate(min(mn, 1.0 - mx) / max(mx, 1e-4));
		float3 wgt = -sqrt(amp) * lerp(0.125, 0.2, sharpen) * sharpen * 1.6;
		c = saturate((c + (n + s + e + w) * wgt) / (1.0 + 4.0 * wgt));
	}
	return float4(c, 1);
}

// Final output. With the pre-UI scene copy, the result is only written where the screen still
// shows the plain scene (no menu, window or panel drawn over it): everything else keeps the UI.
float4 PS_Output(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
	if (XPTDlaaActive && DebugView == 0) return float4(FetchBB(int2(vpos.xy)), 1);  // DLAA writes the image instead
	float4 c = OutputCore(vpos, uv);
	if (XPTSceneValid && DebugView != 10)
	{
		int2 p = int2(vpos.xy);
		float3 b = FetchBB(p);
		float3 d = abs(b - LinearToSrgb(FetchUnderUi(p)));
		if (max(d.r, max(d.g, d.b)) > 1.5 / 255.0) return float4(b, 1);  // UI here
	}
	return c;
}

technique XPTemporal <
	ui_label = "XPTemporal TAA";
	ui_tooltip = "Temporal anti-aliasing for X-Plane 12. Requires the XPTemporal plugin.\nDisable FXAA/MSAA in X-Plane and other AA effects in ReShade.";
>
{
	pass Decode  { VertexShader = PostProcessVS; PixelShader = PS_Decode;  RenderTarget = texXPTData; }
	pass Validate { VertexShader = PostProcessVS; PixelShader = PS_Validate; RenderTarget = texXPTValid; }
	pass Motion  { VertexShader = PostProcessVS; PixelShader = PS_Motion;  RenderTarget0 = texXPTMotion; RenderTarget1 = texXPTHypErr; }
	pass Resolve { VertexShader = PostProcessVS; PixelShader = PS_Resolve; RenderTarget = texXPTResolve; }
	pass Store   { VertexShader = PostProcessVS; PixelShader = PS_Store;   RenderTarget0 = texXPTHistory; RenderTarget1 = texXPTPrevDepth; RenderTarget2 = texXPTPrevRaw; }
	pass Output  { VertexShader = PostProcessVS; PixelShader = PS_Output; }
}

// DLAA composite: rendered by the add-on right after DLSS ran (never from the effect list).
// Writes the DLSS result wherever the screen still shows the plain scene (no UI on top).
float4 PS_DLAAOut(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
	int2 p = int2(vpos.xy);
	float3 b = FetchBB(p);
	if (DebugView != 0) return float4(b, 1);  // debug views come from the TAA path
	float3 d = abs(b - LinearToSrgb(FetchUnderUi(p)));
	if (max(d.r, max(d.g, d.b)) > 1.5 / 255.0) return float4(b, 1);  // UI here
	float3 c = LinearToSrgb(tex2Dfetch(sXPTDlss, p).rgb);
	// propeller disc: DLSS drops its history there like any temporal method; use our TAA
	// result, which keeps accumulating inside the disc (soft edge)
	// fades out with fast screen motion like in the TAA pass, where DLSS keeps more detail
	float pw = PropWeight(p, uv);
	if (pw > 0.0)
	{
		int2 pm = MvLowRes() ? int2((float2(p) + 0.5) * float2(MvSize()) / float2(BUFFER_WIDTH, BUFFER_HEIGHT)) : p;
		pw *= PropMotionFade(length(tex2Dfetch(sXPTMotion, pm).xy * float2(BUFFER_WIDTH, BUFFER_HEIGHT)));
		c = lerp(c, tex2Dfetch(sXPTResolve, p).rgb, pw);
	}
	return float4(c, 1);
}

technique XPTemporalDLAA < hidden = true; enabled = false; >
{
	pass DLAAOut { VertexShader = PostProcessVS; PixelShader = PS_DLAAOut; }
}
