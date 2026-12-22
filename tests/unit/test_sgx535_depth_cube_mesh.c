// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define POULSBACK_DEPTH_WINDOW_MESH_MAIN depth_main
#include "test_sgx535_depth_window_mesh.c"
#undef POULSBACK_DEPTH_WINDOW_MESH_MAIN
#include "depth_cube_reference.h"

static void save(const char *dir, const char *name, const void *data, size_t bytes)
{
    char p[4096];
    int n = snprintf(p, sizeof(p), "%s/%s", dir, name);
    CHECK(n > 0 && (size_t)n < sizeof(p));
    FILE *f = fopen(p, "wbx");
    CHECK(f);
    CHECK(fwrite(data, 1, bytes, f) == bytes);
    CHECK(!fclose(f));
}
static void cube_vertices(struct sgx535_window_mesh_vertex *v, uint32_t *indices,
                          uint32_t clip_words[36][4], unsigned order, unsigned width,
                          unsigned height)
{
    for (unsigned i = 0; i < DEPTH_CUBE_VERTICES; i++) {
        unsigned triangle = order == 1 ? 11u - i / 3u : i / 3u;
        unsigned corner = i % 3u;
        if (order == 2 && corner)
            corner = 3u - corner;
        float clip[4], color[4], window_words[4];
        depth_cube_input(triangle * 3u + corner, clip, color);
        window_words[0] = clip[0] * ((float)width * .5f) + (float)width * .5f;
        window_words[1] = clip[1] * ((float)height * -.5f) + (float)height * .5f;
        window_words[2] = clip[2] * .5f + .5f;
        window_words[3] = 1.f;
        memcpy(clip_words[i], clip, 16);
        memcpy(v[i].window_xyz_reciprocal_w, window_words, 16);
        memcpy(v[i].rgba, color, 16);
        indices[i] = i;
    }
}
static void cube_save(const char *directory, unsigned order, unsigned width, unsigned height,
                      const char *suffix, const void *data, size_t bytes)
{
    char name[96];
    int n = width == 16 && height == 16
                ? snprintf(name, sizeof(name), "cube-f2-o%u.%s.original.bin", order, suffix)
                : snprintf(name, sizeof(name), "cube-w%u-h%u-f2-o%u.%s.original.bin", width, height,
                           order, suffix);
    CHECK(n > 0 && (size_t)n < sizeof(name));
    save(directory, name, data, bytes);
}
int main(int argc, char **argv)
{
    const unsigned capacity = 4096, scratch_capacity = 8192;
    CHECK(argc == 1 || argc == 2);
    CHECK(depth_main() == 0);
    struct sgx535_window_mesh_vertex vertices[36];
    uint32_t indices[36], clip[36][4];
    struct sgx535_depth_window_mesh_workspace *work = calloc(1, sizeof(*work));
    struct sgx535_depth_window_mesh_task *task = malloc(sizeof(*task)), *old = malloc(sizeof(*old));
    struct sgx535_window_mesh_task *literal = malloc(sizeof(*literal));
    uint8_t *geometry = malloc(capacity), *scratch = malloc(scratch_capacity),
            *expected = malloc(capacity), *old_geometry = malloc(capacity);
    CHECK(work && task && old && literal && geometry && scratch && expected && old_geometry);
    static const unsigned dimensions[][2] = {{16, 16}, {64, 64}, {1280, 800}};
    for (unsigned size = 0; size < 3; size++)
        for (unsigned order = 0; order < (size == 2 ? 1u : 3u); order++) {
            unsigned width = dimensions[size][0], height = dimensions[size][1];
            struct sgx535_window_mesh_request m = request(vertices, indices, 36, 36, width, height);
            struct sgx535_depth_window_mesh_single_sample_request s;
            struct sgx535_depth_window_mesh_binding bind;
            struct sgx535_depth_window_mesh_ordered *o;
            struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
            m.order = SGX535_WINDOW_MESH_DEINDEXED;
            single_request(&s, &m);
            s.mesh.scene.packed_background_argb = 0xff000000u;
            cube_vertices(vertices, indices, clip, order, width, height);
            memset(geometry, 0xa5, capacity);
            CHECK(single_build(&s, task, geometry, capacity, work, scratch, scratch_capacity) ==
                  SGX535_TASK_OK);
            depth_binding(task, &bind);
            uint32_t bytes = task->seed.foreground.geometry.bytes;
            CHECK(bytes == 1300 &&
                  task->depth.allocation_bytes ==
                      (uint64_t)((width + 31u) & ~31u) * ((height + 31u) & ~31u) * 4u);
            complete_oracle(&s, task, geometry, literal, expected);
            o = create_one(&s);
            CHECK(!bind_one(&s, o, &bind, &bound) && bound);
            depth_bound_oracle(&s, task, sgx535_depth_window_mesh_ordered_view(o),
                               sgx535_depth_window_mesh_ordered_bound_view(bound), &bind, literal);
            CHECK(task->seed.foreground.vertex_count == 36 &&
                  task->seed.foreground.index_count == 36);
            CHECK(task->seed.foreground.fragment_code_bytes == 144);
            for (unsigned i = bytes; i < capacity; i++)
                CHECK(geometry[i] == 0xa5);
            if (argc == 2) {
                /* The files the reference script reads. */
                cube_save(argv[1], order, width, height, "clip", clip, sizeof(clip));
                cube_save(argv[1], order, width, height, "vertices", vertices, sizeof(vertices));
                cube_save(argv[1], order, width, height, "indices", indices, sizeof(indices));
                cube_save(argv[1], order, width, height, "geometry", geometry, bytes);
            }
            sgx535_depth_window_mesh_ordered_bound_destroy(bound);
            sgx535_depth_window_mesh_ordered_destroy(o);
            *old = *task;
            memcpy(old_geometry, geometry, capacity);
            for (unsigned i = 0; i < 36; i++) {
                indices[i] = 36;
                CHECK(single_build(&s, task, geometry, capacity, work, scratch, scratch_capacity) ==
                      SGX535_TASK_UNSUPPORTED);
                CHECK(!memcmp(task, old, sizeof(*task)) &&
                      !memcmp(geometry, old_geometry, capacity));
                indices[i] = i;
            }
            CHECK(single_build(&s, task, geometry, bytes - 1u, work, scratch, scratch_capacity) ==
                  SGX535_TASK_INVALID);
            CHECK(!memcmp(task, old, sizeof(*task)) && !memcmp(geometry, old_geometry, capacity));
        }
    free(old_geometry);
    free(expected);
    free(scratch);
    free(geometry);
    free(literal);
    free(old);
    free(task);
    free(work);
    printf(
        "cube depth mesh: %u checks; 16x16/64x64 plus 1280x800 construction; 12 triangles/36 vertices; D24S8; CPU only\n",
        checks);
    return 0;
}
