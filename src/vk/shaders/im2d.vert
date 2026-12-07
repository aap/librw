#version 450
#extension GL_GOOGLE_include_directive : require
#include "header.vert"

layout(location = ATTRIB_POS)	in vec4 in_pos;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_tex0;
layout(location = 2) out float v_fog;

void
main(void)
{
	gl_Position = in_pos;
	gl_Position.xy = gl_Position.xy * u_xform.xy + u_xform.zw;
	v_fog = DoFog(gl_Position.w);
	gl_Position.xyz *= gl_Position.w;
	v_color = in_color;
	v_tex0 = in_tex0;
	gl_Position = ToVulkanClip(gl_Position);
}
