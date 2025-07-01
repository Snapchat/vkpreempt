/*
 * Copyright 2025 Snap Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#version 450

layout(push_constant) uniform PushConstants {
    uint cell_count;
    uint loop_count;
    float time;
    float width;
    float height;
} pc;

/*
 * Computes a vertex position in [0,1]² for a vertex index in a triangle strip
 * forming a tessellated grid by stitching together rows in a zig-zag pattern.
 *
 * For cell_count 3:
 *
 *      +---+---+---+
 *      |\  |\  |\  |
 *      | \ | \ | \ |
 *      |  \|  \|  \|
 *      +---+---+---+
 *      |  /|  /|  /|
 *      | / | / | / |
 *      |/  |/  |/  |
 *      1---3---5--7/8 <- the last vertex of each row is repeated to emit
 *      |\  |\  |\  |     degenerate triangles in a continuous strip
 *      | \ | \ | \ |
 *      |  \|  \|  \|
 *      0---2---4---6
 */
vec2 make_grid_vertex(const int id, const uint cell_count)
{
    // each row is formed by a triangle strip with two triangles per cell
    const uint vertices_per_row = (cell_count + 1u) * 2u;

    const uint row = id / vertices_per_row;
    const uint column = (id % vertices_per_row) / 2u;

    const vec2 position = vec2(
      // if the vertex is in an odd row, we go from right to left
      !bool(row & 1) ? float(column) : float(cell_count - column),
      // if the vertex index is odd, it is at the top of this row
      float(row + (id & 1))
    );

    // scale the position to [0,1]² (assuming as many rows as columns)
    return position * (1.0 / float(cell_count));
}

void main() {
  gl_Position = vec4(make_grid_vertex(gl_VertexIndex, pc.cell_count) * 2.0 - 1.0, 0.0, 1.0);
}