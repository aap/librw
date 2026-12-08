#version 450
#extension GL_GOOGLE_include_directive : require
#include "header.vert"

layout(location = ATTRIB_POS)	in vec3 in_pos;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_tex0;
layout(location = 2) out float v_fog;

void
main(void)
{
	vec4 Vertex = u_world * vec4(in_pos, 1.0);
	gl_Position = u_proj * u_view * Vertex;
	vec3 Normal = mat3(u_world) * in_normal;

#ifdef TEX0_TRANSFORM
	// stage 0's texture transform, d3d's D3DTS_TEXTURE0 with D3DTTFF_COUNT2
	v_tex0 = (u_texMatrix0 * vec4(in_tex0, 0.0, 1.0)).xy;
#else
	v_tex0 = in_tex0;
#endif

	v_color = in_color;
	v_color.rgb += u_ambLight.rgb*surfAmbient;
	v_color.rgb += DoDynamicLight(Vertex.xyz, Normal)*surfDiffuse;
	v_color = clamp(v_color, 0.0, 1.0);
	v_color *= u_matColor;

	v_fog = DoFog(gl_Position.w);
	gl_Position = ToVulkanClip(gl_Position);
}
