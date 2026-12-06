const char *default_vert_src =
"#ifdef TEX0_TRANSFORM\n"
"// stage 0's texture transform, d3d's D3DTS_TEXTURE0 with D3DTTFF_COUNT2\n"
"uniform mat4 u_texMatrix0;\n"
"#endif\n"

"VSIN(ATTRIB_POS)	vec3 in_pos;\n"

"VSOUT vec4 v_color;\n"
"VSOUT vec2 v_tex0;\n"
"VSOUT float v_fog;\n"

"void\n"
"main(void)\n"
"{\n"
"	vec4 Vertex = u_world * vec4(in_pos, 1.0);\n"
"	gl_Position = u_proj * u_view * Vertex;\n"
"	vec3 Normal = mat3(u_world) * in_normal;\n"

"#ifdef TEX0_TRANSFORM\n"
"	v_tex0 = (u_texMatrix0 * vec4(in_tex0, 0.0, 1.0)).xy;\n"
"#else\n"
"	v_tex0 = in_tex0;\n"
"#endif\n"

"	v_color = in_color;\n"
"	v_color.rgb += u_ambLight.rgb*surfAmbient;\n"
"	v_color.rgb += DoDynamicLight(Vertex.xyz, Normal)*surfDiffuse;\n"
"	v_color = clamp(v_color, 0.0, 1.0);\n"
"	v_color *= u_matColor;\n"

"	v_fog = DoFog(gl_Position.w);\n"
"}\n"
;
