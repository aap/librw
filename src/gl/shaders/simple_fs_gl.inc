const char *simple_frag_src =
"uniform sampler2D tex0;\n"

"FSIN vec4 v_color;\n"
"FSIN vec2 v_tex0;\n"
"FSIN float v_fog;\n"

"// ReBase: setelan grafik, ubah angkanya\n"
"#define RB_SATURASI 1.15\n"
"#define RB_KONTRAS  1.08\n"
"#define RB_NUANSA   vec3(1.06, 0.99, 0.90)\n"

"void\n"
"main(void)\n"
"{\n"
"	vec4 color = v_color*texture(tex0, vec2(v_tex0.x, 1.0-v_tex0.y));\n"

"	// color grading: saturasi, kontras, nuansa sore\n"
"	float abu = dot(color.rgb, vec3(0.299, 0.587, 0.114));\n"
"	color.rgb = mix(vec3(abu), color.rgb, RB_SATURASI);\n"
"	color.rgb = (color.rgb - 0.5)*RB_KONTRAS + 0.5;\n"
"	color.rgb = clamp(color.rgb*RB_NUANSA, 0.0, 1.0);\n"

"	// kabut lebih halus\n"
"	float kabut = smoothstep(0.0, 1.0, v_fog);\n"
"	color.rgb = mix(u_fogColor.rgb, color.rgb, kabut);\n"

"	DoAlphaTest(color.a);\n"
"	FRAGCOLOR(color);\n"
"}\n"

;
