// set 0: uniform buffers (all VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
// set 1: combined image samplers
// keep in sync with vkshader.h

layout(std140, set = 0, binding = 0) uniform State
{
	vec4  u_alphaRef;	// x = low, y = high; discard if a < low || a >= high
	vec4  u_fogData;	// start, end, range, disable
	vec4  u_fogColor;
};

#define u_fogStart (u_fogData.x)
#define u_fogEnd (u_fogData.y)
#define u_fogRange (u_fogData.z)
#define u_fogDisable (u_fogData.w)

layout(std140, set = 0, binding = 1) uniform Scene
{
	mat4 u_proj;
	mat4 u_view;
};

#define MAX_LIGHTS 8

layout(push_constant) uniform Push
{
	mat4  u_world;
	vec4  u_matColor;
	vec4  u_surfProps;	// amb, spec, diff, extra
};

layout(std140, set = 0, binding = 2) uniform Object
{
	vec4  u_ambLight;
	vec4  u_lightParams[MAX_LIGHTS];	// type, radius, minusCosAngle, hardSpot
	vec4  u_lightPosition[MAX_LIGHTS];
	vec4  u_lightDirection[MAX_LIGHTS];
	vec4  u_lightColor[MAX_LIGHTS];
	mat4  u_texMatrix0;	// uv anim (TEX0_TRANSFORM)
	mat4  u_texMatrix;	// env map
	vec4  u_colorClamp;
	vec4  u_envColor;
	vec4  u_fxparams;	// shininess, disableFBA
	vec4  u_xform;	// im2d
};

#define surfAmbient (u_surfProps.x)
#define surfSpecular (u_surfProps.y)
#define surfDiffuse (u_surfProps.z)

#define MAX_BONES 64
layout(std140, set = 0, binding = 3) uniform Bones
{
	mat4 u_boneMatrices[MAX_BONES];
};

// application uniforms, members in the order of registerUniform
// the application defines USER_UNIFORMS before the header, e.g.
// #define USER_UNIFORMS vec4 u_tint; mat4 u_xform;
#ifdef USER_UNIFORMS
layout(std140, set = 0, binding = 4) uniform User
{
	USER_UNIFORMS
};
#endif
