#version 450
#extension GL_GOOGLE_include_directive : require
// simple.frag with a tint from an application uniform, the -tint example of model3d
#define USER_UNIFORMS vec4 u_tint;
#include "header.frag"

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_tex0;
layout(location = 2) in float v_fog;

void
main(void)
{
	vec4 color = v_color*texture(tex0, TEXCOORD(v_tex0))*u_tint;
	color.rgb = mix(u_fogColor.rgb, color.rgb, v_fog);
	DoAlphaTest(color.a);
	fragColor = color;
}
