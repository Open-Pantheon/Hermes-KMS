/* SPDX-License-Identifier: GPL-2.0 */
#ifndef HERMES_PATTERN_GL_H
#define HERMES_PATTERN_GL_H

/* Include after the caller's GL loader. */
#include <stdio.h>

static GLuint hermes_pattern_shader(GLenum type, const char *version, const char *source)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	const char *parts[] = { version, source };
	glShaderSource(s, 2, parts, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[2048];
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "FAIL shader: %s\n", log);
		glDeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint hermes_pattern_program(int gles)
{
	const char *version = gles ? "#version 300 es\nprecision highp float; precision highp int;\n"
				   : "#version 330 core\n";
	const char *vs =
		"void main(){ vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
		"gl_Position=vec4(p*2.0-1.0,0.0,1.0); }\n";
	const char *fs =
		"out vec4 color; uniform uint seed, bits; void main(){"
		"uvec2 p=uvec2(gl_FragCoord.xy);"
		"uint v=p.x*1664525u+p.y*1013904223u+seed;"
		"v^=v>>16; v*=2246822519u; v^=v>>13;"
		"uint mask=(1u<<bits)-1u;"
		"uvec3 rgb=uvec3(v,v>>bits,v>>(2u*bits)) & uvec3(mask);"
		"color=vec4(vec3(rgb)/float(mask),1.0); }\n";
	GLuint vertex = hermes_pattern_shader(GL_VERTEX_SHADER, version, vs);
	GLuint fragment = hermes_pattern_shader(GL_FRAGMENT_SHADER, version, fs);
	if (!vertex || !fragment) {
		if (vertex) glDeleteShader(vertex);
		if (fragment) glDeleteShader(fragment);
		return 0;
	}
	GLuint program = glCreateProgram();
	glAttachShader(program, vertex);
	glAttachShader(program, fragment);
	glLinkProgram(program);
	glDeleteShader(vertex);
	glDeleteShader(fragment);
	GLint ok = 0;
	glGetProgramiv(program, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[2048];
		glGetProgramInfoLog(program, sizeof(log), NULL, log);
		fprintf(stderr, "FAIL program link: %s\n", log);
		glDeleteProgram(program);
		return 0;
	}
	return program;
}
#endif
