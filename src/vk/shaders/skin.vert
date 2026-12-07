#version 450
#extension GL_GOOGLE_include_directive : require
#include "header.vert"

layout(location = ATTRIB_POS)	in vec3 in_pos;

layout(location = 0) out vec4 v_color;
layout(location = 1) out vec2 v_tex0;
layout(location = 2) out float v_fog;
#ifdef ENVMAP
layout(location = 3) out vec4 v_envColor;
layout(location = 4) out vec2 v_tex1;
#endif

void
main(void)
{
	vec3 SkinVertex = vec3(0.0, 0.0, 0.0);
	vec3 SkinNormal = vec3(0.0, 0.0, 0.0);
	for(int i = 0; i < 4; i++){
		SkinVertex += (u_boneMatrices[int(in_indices[i])] * vec4(in_pos, 1.0)).xyz * in_weights[i];
		SkinNormal += (mat3(u_boneMatrices[int(in_indices[i])]) * in_normal) * in_weights[i];
	}

	vec4 Vertex = u_world * vec4(SkinVertex, 1.0);
	gl_Position = u_proj * u_view * Vertex;
	vec3 Normal = mat3(u_world) * SkinNormal;

#ifdef TEX0_TRANSFORM
	// stage 0's texture transform, d3d's D3DTS_TEXTURE0 with D3DTTFF_COUNT2
	v_tex0 = (u_texMatrix0 * vec4(in_tex0, 0.0, 1.0)).xy;
#else
	v_tex0 = in_tex0;
#endif
#ifdef ENVMAP
	v_tex1 = (u_texMatrix * vec4(Normal, 1.0)).xy;
#endif

	v_color = in_color;
	v_color.rgb += u_ambLight.rgb*surfAmbient;
	v_color.rgb += DoDynamicLight(Vertex.xyz, Normal)*surfDiffuse;
	v_color = clamp(v_color, 0.0, 1.0);
#ifdef ENVMAP
	v_envColor = max(v_color, u_colorClamp) * u_envColor;
#endif
	v_color *= u_matColor;

	v_fog = DoFog(gl_Position.w);
	gl_Position = ToVulkanClip(gl_Position);
}
