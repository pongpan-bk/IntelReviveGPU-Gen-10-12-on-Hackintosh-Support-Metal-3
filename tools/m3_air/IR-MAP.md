# IR map of the QuartzCore ubershaders CARenderer uses (m3, 2026-12-23)

Source: `/System/Library/Frameworks/QuartzCore.framework/Resources/default.metallib`
(fat container, 19 slices; the `air64` slice is read by `build/mtlb_extract.py`),
disassembled with the locally built LLVM 24 `llvm-dis` into `/tmp/mtlb/<name>.ll`.

Everything below is read off the real IR (`%struct... = type`, `air.*` argument
metadata, `!tbaa.struct` nodes), not from documentation.

## Functions

| shader | AIR size | role |
|---|---|---|
| `fixed_vert_lph_spc` | 11,340 B | vertex, "position + color" path (no vertex buffer, no config struct) |
| `fixed_vert_lph_gen` | 12,812 B | vertex, generic path (vertex buffer + config struct) |
| `fixed_vert_lpf_gen` | 12,904 B | vertex, generic path, no perspective matrix |
| `fixed_frag_lph_cph` | 113,900 B | fragment, half colour, half texture |
| `fixed_frag_lph_cpf` | 113,556 B | fragment, half colour, float colour parameter |

## Vertex inputs (buffer/attribute table, from `air.vertex` metadata)

`fixed_vert_lph_spc`:

| slot | kind | location | type | name |
|---|---|---|---|---|
| 0 | `air.vertex_input` | 0 | float4 | `position` |
| 1 | `air.vertex_input` | 4 | float | `point_size` |
| 2 | `air.vertex_input` | 1 | float2 | `texcoord0` |
| 3 | `air.vertex_input` | 2 | float2 | `texcoord1` |
| 4 | `air.vertex_input` | 3 | half4 | `color` |
| 5 | `air.buffer` | buffer 2 | float4x4 (64 B) | `mvp_matrix` |
| 6 | `air.buffer` | buffer 3 | float4 (16 B) | `texture_matrix` |
| 7 | `air.buffer` | buffer 4 | float4 (16 B) | `chroma_matrix` |

`fixed_vert_lph_gen` / `fixed_vert_lpf_gen` add the generic machinery:

| slot | kind | location | type | name |
|---|---|---|---|---|
| 0 | `air.buffer` (read_write) | buffer 1 | void | `vertex_buffer` |
| 1 | `air.vertex_id` | — | uint | `vid` |
| 2 | `air.buffer` | buffer 0 | `CA::OGL::Metal::VertexShaderConfig` (4 B) | `config` |
| 3 | `air.buffer` | buffer 2 | float4x4 (64 B) | `mvp_matrix` |
| 4 | `air.buffer` | buffer 3 | float4 | `texture_matrix` |
| 5 | `air.buffer` | buffer 4 | float4 | `chroma_matrix` |

### `CA::OGL::Metal::VertexShaderConfig`

```llvm
%struct = type { [2 x i8], i8, i8 }        ; 4 bytes
```

| offset | field | evidence |
|---|---|---|
| 0 | `texcoord_counts` (uchar, 2 slots) | `air.struct_type_info`, `!tbaa.struct` |
| 2 | `layout` (uchar) | `!tbaa.struct !109` (`!110, i64 2`) |
| 3 | `has_vertex_color` (bool) | `!tbaa.struct !109` (`!102, i64 3`) |

**Correction to the earlier assumption:** this struct has **no `base_color`** and
no matrix; `mvp_matrix`, `texture_matrix` and `chroma_matrix` are separate
`air.buffer` arguments (buffers 2, 3, 4).

## Fragment arguments (`fixed_frag_lph_cph`)

| kind | location | type | name |
|---|---|---|---|
| `air.position` (center, no_perspective) | — | float4 | `position` |
| `air.fragment_input` ×10 | — | float2/half4 | `texcoord{0,1}{A,B}_{per,lin}`, `color_{per,lin}` |
| `air.buffer` | 0 | `FragmentShaderConfig` (52 B) | `config_buffer` |
| `air.buffer` | 1 | `CA::OGL::Metal::Uniform` (256 B) | `uniforms` |
| `air.buffer` | 2 | float | `lod_bias` |
| `air.buffer` | 5 | half | `noise_scale` |
| `air.buffer` | 3 | half4 | `ycbcr_matrix` |
| `air.buffer` | 7 | `CA::OGL::Metal::GammaLUTs` (131,072 B) | `gamma_luts` |
| `air.buffer` | 8 | half | `asg_77_weights` |
| `air.buffer` | 4 | half4 / float4 | `colorP` |
| `air.texture` ×15 | 0..14 | texture2d/3d<half> | `attachment_0..2`, `img_tex_0A..1C`, `noise_tex`, `color_trc0/1`, `color_cube0/1`, `lut_tex` |
| `air.sampler` | 0.. | sampler | `img_samp_0..` |
| `air.render_target` (fc-gated) | 0, 1, 2 | half4 | `dest_0`, `dest_1`, `dest_2` |

### `CA::OGL::Metal::FragmentShaderConfig`

```llvm
%Image  = type <{ i8, i8, i8, i8, <4 x i8>, <2 x i8>, i8, i8, i8, i8, i8, i8 }>   ; 16 bytes
%struct = type { [2 x %Image], i8 ×17, [3 x i8] }                                  ; 52 bytes
```

| offset | field |
|---|---|
| 0 | `images[2]` (Image: fields at 0, 1, 2, 4, 8, 10, 11, 12, 13, 14) |
| 32 | `layout` |
| 33 | `texture_function` |
| 34 | `blend_function` |
| 35 | `destination_function` |
| 36 | `image_count` |
| 37 | `dest_index` |
| 38 | `dest_count` |
| 39 | `noise_width` |
| 40 | `has_vertex_color` |
| 41 | `clamp_color` |
| 42 | `extended_range` |
| 43 | `unbounded_range` |
| 44 | `debug_xr` |
| 45 | `has_premultiply` |
| 46 | `has_hdr_scale` |
| 47 | `has_edr_factor` |
| 48 | `has_lut_texture` |

### `CA::OGL::Metal::Uniform<half>` (256 B)

| offset | type | name |
|---|---|---|
| 0 | float4 | `image_arg` |
| 96 | half4 | `blend_arg` |
| 144 | half | `edr_factors` |
| 148 | half | `hdr_scale` |
| 152 | uchar | `premultiply` |
| 153 | uchar | `linear_edr` |
| 156 | half2 | `clamp_range` |
| 160 | float4 | `filter_arg` |
| 192 | float4 | `coord_arg` |
| 208 | (anon, 48 B) | nested template field |

## Function constants

Both shader families are ubershaders: the entry points carry tens of
`@*.MTL_FC_INIT_*` globals in section `air.fc_initializer` (5 for
`fixed_vert_lph_spc`, 6 for the other vertex functions, 56 for the fragment
functions) and `air.is_function_constant_defined` queries. A driver has to
specialize them before codegen; `tools/m3_air_compile_test.cpp` does that
(all zero by default, `M3_FC_VALUES="substr=value,..."` to override).

## Output tuple

`fixed_vert_lph_spc` returns a 13-field struct (position, point size, 10
varyings, ...), each metadata entry of `air.vertex` operand 1 matching one field.
The fragment functions return void and write colour through the `dest_0..2`
arguments; `m3_air_compile_test` rewrites those into return-value fields so the
Gen12 compiler's render-target epilogue can emit the RT write messages.
