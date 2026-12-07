#version 450
#extension GL_GOOGLE_include_directive : require
#include "header.frag"

#define shininess (u_fxparams.x)
#define disableFBA (u_fxparams.y)

layout(location = 0) in vec4 v_color;
layout(location = 1) in vec2 v_tex0;
layout(location = 2) in float v_fog;
layout(location = 3) in vec4 v_envColor;
layout(location = 4) in vec2 v_tex1;

void
main(void)
{
	vec4 pass1 = v_color;
	pass1 *= texture(tex0, TEXCOORD(v_tex0));

	vec4 pass2 = v_envColor*shininess*texture(tex1, TEXCOORD(v_tex1));

	pass1.rgb = mix(u_fogColor.rgb, pass1.rgb, v_fog);
	pass2.rgb = mix(vec3(0.0, 0.0, 0.0), pass2.rgb, v_fog);

	float fba = max(pass1.a, disableFBA);
	vec4 color;
	color.rgb = pass1.rgb*pass1.a + pass2.rgb*fba;
	color.a = pass1.a;

	DoAlphaTest(color.a);

	fragColor = color;
}
