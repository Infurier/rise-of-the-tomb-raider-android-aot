#version 450
// upscale-v1: Snapdragon Game Super Resolution 1 (SGSR1), adapted from
// sgsr/v1/include/glsl/sgsr1_shader_mobile.frag in
// SnapdragonGameStudios/snapdragon-gsr d926f07 (BSD-3-Clause, see
// gfx/upscale/LICENSE_SGSR1.txt). Adaptations only: GLSL 450 for
// Vulkan, ViewportInfo/EdgeSharpness as push constants, the texture
// coordinate derived from gl_FragCoord and the pushed output size (no
// textureSize), const operation mode so textureGather's component is a
// constant expression. The filter body is upstream's.
//============================================================================================================
//
//
//                  Copyright (c) 2025, Qualcomm Innovation Center, Inc. All rights reserved.
//                              SPDX-License-Identifier: BSD-3-Clause
//
//============================================================================================================

precision mediump float;
precision highp int;
layout(set = 0, binding = 0) uniform mediump sampler2D uSrc;
// viewport = {1/srcW, 1/srcH, srcW, srcH} (upstream ViewportInfo[0]);
// misc = {dstW, dstH, edgeSharpness, 0}. Padded to the shared 64-byte
// push-constant range the FSR1 passes use.
layout(push_constant) uniform Push {
    highp vec4 viewport; highp vec4 misc; vec4 pad0; vec4 pad1;
} pc;
layout(location = 0) out vec4 oColor;

float fastLanczos2(float x)
{
	float wA = x-4.0;
	float wB = x*wA-wA;
	wA *= wA;
	return wB*wA;
}
vec2 weightY(float dx, float dy,float c, float std)
{
	float x = ((dx*dx)+(dy* dy))* 0.55 + clamp(abs(c)*std, 0.0, 1.0);
	float w = fastLanczos2(x);
	return vec2(w, w * c);	
}

void main()
{
	highp vec2 uv = gl_FragCoord.xy / pc.misc.xy;
	const int mode = 1; // RGBA operation mode (upstream OperationMode 1)
	float edgeThreshold = 8.0/255.0; // upstream EdgeThreshold
	float edgeSharpness = pc.misc.z; // upstream EdgeSharpness, launcher Low/Default/High = 1.2/1.6/2.0

	vec4 color;
	if(mode == 1)
		color.xyz = textureLod(uSrc,uv,0.0).xyz;
	else
		color.xyzw = textureLod(uSrc,uv,0.0).xyzw;

	highp float xCenter;
	xCenter = abs(uv.x+-0.5);
	highp float yCenter;
	yCenter = abs(uv.y+-0.5);

	//todo: config the SR region based on needs
	//if ( mode!=4 && xCenter*xCenter+yCenter*yCenter<=0.4 * 0.4)
	if ( mode!=4)
	{
		highp vec2 imgCoord = ((uv*pc.viewport.zw)+vec2(-0.5,0.5));
		highp vec2 imgCoordPixel = floor(imgCoord);
		highp vec2 coord = (imgCoordPixel*pc.viewport.xy);
		vec2 pl = (imgCoord+(-imgCoordPixel));
		vec4  left = textureGather(uSrc,coord, mode);

		float edgeVote = abs(left.z - left.y) + abs(color[mode] - left.y)  + abs(color[mode] - left.z) ;
		if(edgeVote > edgeThreshold)
		{
			coord.x += pc.viewport.x;

			// GLSL 450 has no precision-qualified constructors; the
			// upstream highp offsets are named highp values instead.
			highp vec2 offX = vec2(pc.viewport.x, 0.0);
			highp vec2 offY = vec2(0.0, pc.viewport.y);
			vec4 right = textureGather(uSrc,coord + offX, mode);
			vec4 upDown;
			upDown.xy = textureGather(uSrc,coord - offY,mode).wz;
			upDown.zw  = textureGather(uSrc,coord + offY, mode).yx;

			float mean = (left.y+left.z+right.x+right.w)*0.25;
			left = left - vec4(mean);
			right = right - vec4(mean);
			upDown = upDown - vec4(mean);
			color.w =color[mode] - mean;

			float sum = (((((abs(left.x)+abs(left.y))+abs(left.z))+abs(left.w))+(((abs(right.x)+abs(right.y))+abs(right.z))+abs(right.w)))+(((abs(upDown.x)+abs(upDown.y))+abs(upDown.z))+abs(upDown.w)));				
			float std = 2.181818/sum;
			
			vec2 aWY = weightY(pl.x, pl.y+1.0, upDown.x,std);				
			aWY += weightY(pl.x-1.0, pl.y+1.0, upDown.y,std);
			aWY += weightY(pl.x-1.0, pl.y-2.0, upDown.z,std);
			aWY += weightY(pl.x, pl.y-2.0, upDown.w,std);			
			aWY += weightY(pl.x+1.0, pl.y-1.0, left.x,std);
			aWY += weightY(pl.x, pl.y-1.0, left.y,std);
			aWY += weightY(pl.x, pl.y, left.z,std);
			aWY += weightY(pl.x+1.0, pl.y, left.w,std);
			aWY += weightY(pl.x-1.0, pl.y-1.0, right.x,std);
			aWY += weightY(pl.x-2.0, pl.y-1.0, right.y,std);
			aWY += weightY(pl.x-2.0, pl.y, right.z,std);
			aWY += weightY(pl.x-1.0, pl.y, right.w,std);

			float finalY = aWY.y/aWY.x;

			float maxY = max(max(left.y,left.z),max(right.x,right.w));
			float minY = min(min(left.y,left.z),min(right.x,right.w));
			finalY = clamp(edgeSharpness*finalY, minY, maxY);
					
			float deltaY = finalY -color.w;	
			
			//smooth high contrast input
			deltaY = clamp(deltaY, -23.0 / 255.0, 23.0 / 255.0);

			color.x = clamp((color.x+deltaY),0.0,1.0);
			color.y = clamp((color.y+deltaY),0.0,1.0);
			color.z = clamp((color.z+deltaY),0.0,1.0);
		}
	}

	color.w = 1.0;  //assume alpha channel is not used
	oColor.xyzw = color;
}