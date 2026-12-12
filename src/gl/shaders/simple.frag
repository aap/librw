uniform sampler2D tex0;

FSIN vec4 v_color;
FSIN vec2 v_tex0;
FSIN float v_fog;

// ReBase: setelan grafik, ubah angkanya
#define RB_SATURASI 1.15
#define RB_KONTRAS  1.08
#define RB_NUANSA   vec3(1.06, 0.99, 0.90)

void
main(void)
{
	vec4 color = v_color*texture(tex0, vec2(v_tex0.x, 1.0-v_tex0.y));

	// color grading: saturasi, kontras, nuansa sore
	float abu = dot(color.rgb, vec3(0.299, 0.587, 0.114));
	color.rgb = mix(vec3(abu), color.rgb, RB_SATURASI);
	color.rgb = (color.rgb - 0.5)*RB_KONTRAS + 0.5;
	color.rgb = clamp(color.rgb*RB_NUANSA, 0.0, 1.0);

	// kabut lebih halus
	float kabut = smoothstep(0.0, 1.0, v_fog);
	color.rgb = mix(u_fogColor.rgb, color.rgb, kabut);

	DoAlphaTest(color.a);
	FRAGCOLOR(color);
}

