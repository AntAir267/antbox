/*
 * glslang's C interface with nothing behind it, for the Windows gate (tools/ci/win.sh) on a PC
 * without glslang's source: the Vulkan backend and the window then still link, and an undefined
 * symbol of ours is still an error. Every compile fails with a message saying why, so a program
 * linked with this cannot draw with Vulkan. Never part of a game's build.
 */
#include <stddef.h>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

static const char MSG[] = "built with tools/win/glslang_standin.c: no shader compiler in this program";
static const glslang_resource_t s_limits;

int glslang_initialize_process(void) { return 1; }
const glslang_resource_t *glslang_default_resource(void) { return &s_limits; }
glslang_shader_t *glslang_shader_create(const glslang_input_t *in) { return (glslang_shader_t *)(size_t)(in != NULL); }
void glslang_shader_delete(glslang_shader_t *s) { (void)s; }
int glslang_shader_preprocess(glslang_shader_t *s, const glslang_input_t *in) { (void)s; (void)in; return 0; }
int glslang_shader_parse(glslang_shader_t *s, const glslang_input_t *in) { (void)s; (void)in; return 0; }
const char *glslang_shader_get_info_log(glslang_shader_t *s) { (void)s; return MSG; }
const char *glslang_shader_get_info_debug_log(glslang_shader_t *s) { (void)s; return ""; }
glslang_program_t *glslang_program_create(void) { return NULL; }
void glslang_program_delete(glslang_program_t *p) { (void)p; }
void glslang_program_add_shader(glslang_program_t *p, glslang_shader_t *s) { (void)p; (void)s; }
int glslang_program_link(glslang_program_t *p, int messages) { (void)p; (void)messages; return 0; }
void glslang_program_SPIRV_generate(glslang_program_t *p, glslang_stage_t stage) { (void)p; (void)stage; }
size_t glslang_program_SPIRV_get_size(glslang_program_t *p) { (void)p; return 0; }
void glslang_program_SPIRV_get(glslang_program_t *p, unsigned int *out) { (void)p; (void)out; }
const char *glslang_program_SPIRV_get_messages(glslang_program_t *p) { (void)p; return MSG; }
const char *glslang_program_get_info_log(glslang_program_t *p) { (void)p; return MSG; }
const char *glslang_program_get_info_debug_log(glslang_program_t *p) { (void)p; return ""; }
