#ifndef GL_COMPUTE_HPP_
#define GL_COMPUTE_HPP_

#include "gpu_octree.hpp"

#include <GL/glew.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

namespace gl_compute
{
inline auto create_buffer(gpu_buffer& buf) -> void
{
    if (buf.id == 0) {
        glGenBuffers(1, &buf.id);
    }
}

inline auto destroy_buffer(gpu_buffer& buf) -> void
{
    if (buf.id != 0) {
        glDeleteBuffers(1, &buf.id);
        buf.id = 0;
    }
    buf.capacity = 0;
}

inline auto ensure_buffer(gpu_buffer& buf, const size_t bytes) -> void
{
    if (bytes <= buf.capacity) {
        return;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf.id);
    buf.capacity = std::max<size_t>(bytes, sizeof(std::uint32_t));
    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(buf.capacity), nullptr,
                 GL_DYNAMIC_DRAW);
}

inline auto upload_buffer(gpu_buffer& buf, const void* data, const size_t bytes) -> void
{
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf.id);
    if (bytes == 0) {
        if (buf.capacity == 0) {
            buf.capacity = sizeof(std::uint32_t);
            glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(buf.capacity), nullptr,
                         GL_DYNAMIC_DRAW);
        }
        return;
    }
    if (bytes > buf.capacity) {
        buf.capacity = bytes;
        glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), data,
                     GL_DYNAMIC_DRAW);
    } else {
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(bytes), data);
    }
}

inline auto bind_buffer(const GLuint binding, const gpu_buffer& buf) -> void
{
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, buf.id);
}

inline auto read_buffer(const gpu_buffer& buf, void* dst, const size_t bytes,
                        const size_t offset = 0) -> void
{
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf.id);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(offset),
                       static_cast<GLsizeiptr>(bytes), dst);
}

inline auto copy_buffer(const gpu_buffer& src, const gpu_buffer& dst, const size_t bytes,
                        const size_t src_offset = 0, const size_t dst_offset = 0) -> void
{
    glBindBuffer(GL_COPY_READ_BUFFER, src.id);
    glBindBuffer(GL_COPY_WRITE_BUFFER, dst.id);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER,
                        static_cast<GLintptr>(src_offset), static_cast<GLintptr>(dst_offset),
                        static_cast<GLsizeiptr>(bytes));
}

inline auto compile_program(const std::string& path, unsigned int& program, std::string& error)
    -> bool
{
    std::ifstream file(path);
    if (!file) {
        error = "Could not read compute shader: " + path;
        return false;
    }
    std::ostringstream stream;
    stream << file.rdbuf();
    const std::string source = stream.str();

    const char* source_ptr = source.c_str();
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &source_ptr, nullptr);
    glCompileShader(shader);

    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled == GL_FALSE) {
        GLint length = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<size_t>(std::max(1, length)), '\0');
        glGetShaderInfoLog(shader, length, nullptr, log.data());
        error = "Compute shader compilation failed (" + path + "):\n" + log;
        glDeleteShader(shader);
        return false;
    }

    program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    glDeleteShader(shader);

    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked == GL_FALSE) {
        GLint length = 0;
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
        std::string log(static_cast<size_t>(std::max(1, length)), '\0');
        glGetProgramInfoLog(program, length, nullptr, log.data());
        error = "Compute shader link failed (" + path + "):\n" + log;
        glDeleteProgram(program);
        program = 0;
        return false;
    }
    return true;
}

inline auto destroy_program(unsigned int& program) -> void
{
    if (program != 0) {
        glDeleteProgram(program);
        program = 0;
    }
}

inline auto dispatch(const unsigned int program, const unsigned int count,
                     const unsigned int local_size = 64) -> void
{
    glUseProgram(program);
    glDispatchCompute((count + local_size - 1u) / local_size, 1, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
}

inline auto dispatch_groups(const unsigned int program, const unsigned int groups) -> void
{
    glUseProgram(program);
    glDispatchCompute(groups, 1, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
}
} // namespace gl_compute

#endif
