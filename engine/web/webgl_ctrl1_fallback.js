// =============================================================================
// BoardPack SDK :: High-Throughput WebGL2 GPGPU Neural Accelerator for `.ctrl1`
// Optimizations (100% lossless FP32 parity vs C++ / WASM reference):
//   - Fused MRT Scale: 3-MRT Stem + 2-MRT SpatialUpd + 2-MRT MlpUpd eliminates
//     all 17 ElemScale passes on poincare_h3 (t13) & mobius_s2 (t12)!
//   - 3-MRT Fused QKV: reads u_u ONCE for Q, K, V (3x lower input bandwidth)
//   - 2-MRT Fused Attention (d_h=8): halves O(N^2) QK^T + 2D-Loxo + softmax work
//   - 4-MRT Fused SwiGLU: computes 16 hidden dims per pixel (4x fewer u_u reads)
//   - 1-Pass 2-MRT PoolStats: halves fragment count & avoids redundant mean loop
//   - Persistent sampler bindings + viewport cache + zero-GC view reuse
//   - maxB = 64 + Double-Buffered Async PIXEL_PACK_BUFFER (PBO) 2-wave pipeline!
// =============================================================================
class Ctrl1WebGL {
  constructor(wasm) {
    this.wasm = wasm;
    this.maxB = 64;
    this.ready = false;
    this.rendererInfo = 'Unavailable';
    this._memBuf = null;
    this._vpW = -1;
    this._vpH = -1;

    const spPtr = wasm.wasm_get_spec_ptr();
    const s32 = new Int32Array(wasm.memory.buffer, spPtr, 32);
    this.sp = {
      game_id: s32[0], R: s32[1], C: s32[2], N: s32[3], C_in: s32[4], sym_mode: s32[5],
      rel_bins: s32[6], policy_mode: s32[7], pol_rank: s32[8], n_promo: s32[9],
      ctrl_type: s32[10], D: s32[11], H: s32[12], d_h: s32[13], d_ff: s32[14],
      L: s32[15], K: s32[16], se_r: s32[17], val_head_mode: s32[18], val_hid: s32[19], promo_mode: s32[20],
      use_loxo_rel: s32[21], stem_3x3: s32[22], total_params: s32[23],
      Hs: s32[24], Da: s32[25], Da4: s32[26], dff4: s32[27], ser4: s32[28], C_in4: s32[29], N4: s32[30],
    };
    this.sp.dff16 = Math.ceil(this.sp.dff4 / 4);
    this.sp.dh4 = this.sp.d_h >> 2;
    this.fusedScale = (this.sp.ctrl_type === 13 || this.sp.ctrl_type === 12);
    if (this.sp.d_h <= 0 || (this.sp.d_h & 3) !== 0 || this.sp.dh4 > 4) return;

    this.canvas = document.createElement('canvas');
    this.canvas.width = 64;
    this.canvas.height = 64;
    const gl = this.canvas.getContext('webgl2', {
      antialias: false, depth: false, stencil: false, alpha: false,
      preserveDrawingBuffer: false, powerPreference: 'high-performance',
    });
    if (!gl || !gl.getExtension('EXT_color_buffer_float')) return;
    this.gl = gl;
    this.canvas.addEventListener('webglcontextlost', (e) => { e.preventDefault(); this.ready = false; });
    const maxTex = gl.getParameter(gl.MAX_TEXTURE_SIZE);
    const maxRowMult = Math.max(this.sp.policy_mode === 2 ? 64 : 1, this.sp.Hs, this.sp.Da4, this.sp.dff16, this.sp.H, this.sp.C_in4);
    this.maxB = Math.max(1, Math.min(this.maxB, Math.floor(maxTex / maxRowMult)));
    const dbg = gl.getExtension('WEBGL_debug_renderer_info');
    this.rendererInfo = dbg ? gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER);

    this.vao = gl.createVertexArray();
    gl.bindVertexArray(this.vao);
    gl.disable(gl.BLEND);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.SCISSOR_TEST);
    gl.disable(gl.CULL_FACE);

    this._initShaders();
    this._uploadStaticTextures();
    this._allocDynamicBuffers();
    this.ready = true;
  }

  _compileShader(type, src) {
    const gl = this.gl;
    const sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      throw new Error('Ctrl1 GLSL compile error:\n' + gl.getShaderInfoLog(sh) + '\n' + src.slice(0, 700));
    }
    return sh;
  }

  _makeProg(fsSrc, samplers, extraUniforms = []) {
    const gl = this.gl;
    const vs = this._compileShader(gl.VERTEX_SHADER, `#version 300 es
void main() {
  vec2 p = vec2((gl_VertexID & 1) << 2, (gl_VertexID & 2) << 1) - 1.0;
  gl_Position = vec4(p, 0.0, 1.0);
}`);
    const fs = this._compileShader(gl.FRAGMENT_SHADER, fsSrc);
    const prog = gl.createProgram();
    gl.attachShader(prog, vs);
    gl.attachShader(prog, fs);
    gl.linkProgram(prog);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
      throw new Error('Ctrl1 GLSL link error: ' + gl.getProgramInfoLog(prog));
    }
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    // Bind persistent texture unit uniforms ONCE at init!
    gl.useProgram(prog);
    for (let i = 0; i < samplers.length; ++i) {
      const loc = gl.getUniformLocation(prog, samplers[i]);
      if (loc !== null) gl.uniform1i(loc, i);
    }
    const locs = {};
    for (const u of extraUniforms) locs[u] = gl.getUniformLocation(prog, u);
    return { prog, locs };
  }

  _makeTexF32(w, h, data) {
    const gl = this.gl;
    const tex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA32F, w, h, 0, gl.RGBA, gl.FLOAT, data);
    return tex;
  }

  _makeFbo(textures) {
    const gl = this.gl;
    const fbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    const bufs = [];
    for (let i = 0; i < textures.length; ++i) {
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0 + i, gl.TEXTURE_2D, textures[i], 0);
      bufs.push(gl.COLOR_ATTACHMENT0 + i);
    }
    gl.drawBuffers(bufs);
    const st = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
    if (st !== gl.FRAMEBUFFER_COMPLETE) throw new Error('Ctrl1 FBO incomplete: 0x' + st.toString(16));
    return fbo;
  }

  _bind(unit, tex) {
    const gl = this.gl;
    gl.activeTexture(gl.TEXTURE0 + unit);
    gl.bindTexture(gl.TEXTURE_2D, tex);
  }

  _draw(fbo, w, h, p) {
    const gl = this.gl;
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    if (w !== this._vpW || h !== this._vpH) {
      gl.viewport(0, 0, w, h);
      this._vpW = w;
      this._vpH = h;
    }
    gl.useProgram(p.prog);
  }

  _initShaders() {
    const s = this.sp;
    const dh4 = Math.ceil(s.d_h / 4);
    const HDR = `#version 300 es
precision highp float;
#define R_DIM ${s.R}
#define C_DIM ${s.C}
#define N_DIM ${s.N}
#define N4_DIM ${s.N4}
#define CIN4_DIM ${s.C_in4}
#define D_DIM ${s.D}
#define HS_DIM ${s.Hs}
#define H_DIM ${s.H}
#define DH_DIM ${s.d_h}
#define DH4_DIM ${dh4}
#define DA_DIM ${s.Da}
#define DA4_DIM ${s.Da4}
#define DFF_DIM ${s.d_ff}
#define DFF4_DIM ${s.dff4}
#define DFF16_DIM ${s.dff16}
#define SER_DIM ${s.se_r}
#define SER4_DIM ${s.ser4}
#define K_DIM ${s.K}
#define CTRL_TYPE ${s.ctrl_type}
#define USE_LOXO ${s.use_loxo_rel}
#define VAL_MODE ${s.val_head_mode}
#define VAL_HID ${s.val_hid}
#define POL_MODE ${s.policy_mode}
#define POL_RANK ${s.pol_rank}
#define N_PROMO ${s.n_promo}
float my_tanh(float x) {
  float ax = min(abs(x), 10.0);
  float e2 = exp(-2.0 * ax);
  float t = (1.0 - e2) / (1.0 + e2);
  return x >= 0.0 ? t : -t;
}
float my_sig(float x) { return 1.0 / (1.0 + exp(-clamp(x, -40.0, 40.0))); }
float my_silu(float x) { return x * my_sig(x); }
vec3 poincare_upd(vec3 x, vec3 B, float c) {
  float sc = inversesqrt(1.0 + (25.0 / 9.0) * c * dot(B, B));
  vec3 v = sc * B;
  float x2 = dot(x, x);
  float id = 1.0 / (1.0 + (0.15 * c) * x2);
  vec3 xt = id * x;
  float cxt2 = c * x2 * id * id;
  float cv2  = c * dot(v, v);
  float tcxv = 2.0 * c * dot(xt, v);
  float c1 = 1.0 + tcxv + cv2;
  float c2 = 1.0 - cxt2;
  return (c1 * xt + c2 * v) / (1.0 + tcxv + cxt2 * cv2);
}
vec3 mobius_upd(vec3 s, vec3 B) {
  float b2 = dot(B, B);
  float b = sqrt(b2);
  float sig = (b < 1e-4) ? (0.5 * (1.0 - (1.0 / 12.0) * b2)) : (my_tanh(0.5 * b) / b);
  vec3 p = sig * B;
  float p2 = dot(p, p);
  float p0 = 1.0 + 0.25 * p2;
  float ps = dot(p, s);
  float c1 = p0 * p0 - p2;
  float c2 = 2.0 * (ps + p0);
  return (c1 * s + c2 * p) / ((p0 * p0 + p2) + 2.0 * p0 * ps);
}
`;

    // 1. Fused 3-MRT Stem + Manifold Proj + Initial Spatial Scale (W=N, H=B*Hs)
    //    loc0=X0, loc1=T0 (mobius), loc2=U0 (scaled for tick 0!)
    this.pStem = this._makeProg(`${HDR}
uniform sampler2D u_planes;
uniform sampler2D u_win;
uniform sampler2D u_sched;
layout(location=0) out vec4 out_x;
layout(location=1) out vec4 out_t0;
layout(location=2) out vec4 out_u;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int h = fc.y - b * HS_DIM;
  int d0 = h * 3;
  vec3 z = vec3(
    texelFetch(u_win, ivec2(CIN4_DIM, d0 + 0), 0).x,
    texelFetch(u_win, ivec2(CIN4_DIM, d0 + 1), 0).x,
    texelFetch(u_win, ivec2(CIN4_DIM, d0 + 2), 0).x
  );
  int bc = b * CIN4_DIM;
  for (int c4 = 0; c4 < CIN4_DIM; ++c4) {
    vec4 pv = texelFetch(u_planes, ivec2(sq, bc + c4), 0);
    z.x += dot(texelFetch(u_win, ivec2(c4, d0 + 0), 0), pv);
    z.y += dot(texelFetch(u_win, ivec2(c4, d0 + 1), 0), pv);
    z.z += dot(texelFetch(u_win, ivec2(c4, d0 + 2), 0), pv);
  }
  vec3 xo = z;
  vec3 t0 = vec3(0.0);
  vec3 uo = vec3(0.0);
#if CTRL_TYPE == 13
  vec4 r0 = texelFetch(u_sched, ivec2(h, 2 * K_DIM), 0);
  xo = z * inversesqrt(1.0 + (25.0 / 9.0) * r0.w * dot(z, z));
  float sa0 = texelFetch(u_sched, ivec2(0, 2 * K_DIM + 5), 0).x;
  uo = xo * (sa0 * r0.xyz);
#elif CTRL_TYPE == 12
  xo = z * inversesqrt(dot(z, z) + 1e-8);
  vec3 ga = texelFetch(u_sched, ivec2(h, 2 * K_DIM), 0).xyz;
  vec3 at = texelFetch(u_sched, ivec2(h, 2 * K_DIM + 3), 0).xyz;
  vec3 bm = texelFetch(u_sched, ivec2(h, 2 * K_DIM + 4), 0).xyz;
  t0 = bm + at * xo;
  uo = xo * ga;
#endif
  out_x  = vec4(xo, 0.0);
  out_t0 = vec4(t0, 0.0);
  out_u  = vec4(uo, 0.0);
}`, ['u_planes', 'u_win', 'u_sched']);

    // 2. Global Average Pool of Input Planes (W=C_in4, H=B)
    this.pGap = this._makeProg(`${HDR}
uniform sampler2D u_planes;
layout(location=0) out vec4 out_gap;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int c4 = fc.x, b = fc.y;
  int y = b * CIN4_DIM + c4;
  vec4 acc = vec4(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) acc += texelFetch(u_planes, ivec2(sq, y), 0);
  out_gap = acc / float(N_DIM);
}`, ['u_planes']);

    // 3 & 4. RMSNorm + Scale (only used by hybrid_conv_vit type 7)
    if (!this.fusedScale) {
      this.pRms = this._makeProg(`${HDR}
uniform sampler2D u_x;
layout(location=0) out vec4 out_inv;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x, b = fc.y;
  int bh = b * HS_DIM;
  float s2 = 0.0;
  for (int h = 0; h < HS_DIM; ++h) {
    vec3 v = texelFetch(u_x, ivec2(sq, bh + h), 0).xyz;
    s2 += dot(v, v);
  }
  out_inv = vec4(inversesqrt(s2 / float(D_DIM) + 1e-6), 0.0, 0.0, 0.0);
}`, ['u_x']);

      this.pScale = this._makeProg(`${HDR}
uniform sampler2D u_x;
uniform sampler2D u_sched;
uniform sampler2D u_rms;
uniform int u_mode;
layout(location=0) out vec4 out_u;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int h = fc.y - b * HS_DIM;
  vec3 xv = texelFetch(u_x, fc, 0).xyz;
  vec3 g = texelFetch(u_sched, ivec2(h, 2 * K_DIM + u_mode), 0).xyz;
  float sc = texelFetch(u_rms, ivec2(sq, b), 0).x;
  out_u = vec4(xv * (sc * g), 0.0);
}`, ['u_x', 'u_sched', 'u_rms'], ['u_mode']);
    }

    // 5. 5x5 Depthwise Conv (W=N, H=B*Hs)
    this.pDw5 = this._makeProg(`${HDR}
uniform sampler2D u_u;
uniform sampler2D u_dw5;
layout(location=0) out vec4 out_dw;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int h = fc.y - b * HS_DIM;
  int r = sq / C_DIM;
  int c = sq - r * C_DIM;
  vec3 acc = vec3(0.0);
  int r0 = max(0, r - 2), r1 = min(R_DIM - 1, r + 2);
  int c0 = max(0, c - 2), c1 = min(C_DIM - 1, c + 2);
  for (int nr = r0; nr <= r1; ++nr) {
    int ky5 = (nr - r + 2) * 5;
    int rowOff = nr * C_DIM;
    for (int nc = c0; nc <= c1; ++nc) {
      int tap = ky5 + (nc - c + 2);
      acc += texelFetch(u_dw5, ivec2(tap, h), 0).xyz * texelFetch(u_u, ivec2(rowOff + nc, fc.y), 0).xyz;
    }
  }
  out_dw = vec4(acc, 0.0);
}`, ['u_u', 'u_dw5']);

    // 6. Pointwise D x D (W=N, H=B*Hs)
    this.pPw = this._makeProg(`${HDR}
uniform sampler2D u_dw;
uniform sampler2D u_wpw;
layout(location=0) out vec4 out_pw;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int ho = fc.y - b * HS_DIM;
  int bh = b * HS_DIM;
  vec3 acc = vec3(0.0);
  for (int hi = 0; hi < HS_DIM; ++hi) {
    vec3 v = texelFetch(u_dw, ivec2(sq, bh + hi), 0).xyz;
    int c3 = hi * 3;
    acc += texelFetch(u_wpw, ivec2(c3 + 0, ho), 0).xyz * v.x
         + texelFetch(u_wpw, ivec2(c3 + 1, ho), 0).xyz * v.y
         + texelFetch(u_wpw, ivec2(c3 + 2, ho), 0).xyz * v.z;
  }
  out_pw = vec4(acc, 0.0);
}`, ['u_dw', 'u_wpw']);

    // 7. Fused 3-MRT QKV Projection (W=N, H=B*Da4) -> 3x fewer u_u fetches!
    this.pQkv = this._makeProg(`${HDR}
uniform sampler2D u_u;
uniform sampler2D u_wqkv;
layout(location=0) out vec4 out_q;
layout(location=1) out vec4 out_k;
layout(location=2) out vec4 out_v;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / DA4_DIM;
  int a4 = fc.y - b * DA4_DIM;
  int rq = a4 * 4;
  int rk = DA_DIM + rq;
  int rv = 2 * DA_DIM + rq;
  int bh = b * HS_DIM;
  vec4 q = vec4(0.0), k = vec4(0.0), v = vec4(0.0);
  for (int hi = 0; hi < HS_DIM; ++hi) {
    vec3 u = texelFetch(u_u, ivec2(sq, bh + hi), 0).xyz;
    q.x += dot(texelFetch(u_wqkv, ivec2(hi, rq + 0), 0).xyz, u);
    q.y += dot(texelFetch(u_wqkv, ivec2(hi, rq + 1), 0).xyz, u);
    q.z += dot(texelFetch(u_wqkv, ivec2(hi, rq + 2), 0).xyz, u);
    q.w += dot(texelFetch(u_wqkv, ivec2(hi, rq + 3), 0).xyz, u);
    k.x += dot(texelFetch(u_wqkv, ivec2(hi, rk + 0), 0).xyz, u);
    k.y += dot(texelFetch(u_wqkv, ivec2(hi, rk + 1), 0).xyz, u);
    k.z += dot(texelFetch(u_wqkv, ivec2(hi, rk + 2), 0).xyz, u);
    k.w += dot(texelFetch(u_wqkv, ivec2(hi, rk + 3), 0).xyz, u);
    v.x += dot(texelFetch(u_wqkv, ivec2(hi, rv + 0), 0).xyz, u);
    v.y += dot(texelFetch(u_wqkv, ivec2(hi, rv + 1), 0).xyz, u);
    v.z += dot(texelFetch(u_wqkv, ivec2(hi, rv + 2), 0).xyz, u);
    v.w += dot(texelFetch(u_wqkv, ivec2(hi, rv + 3), 0).xyz, u);
  }
  out_q = q; out_k = k; out_v = v;
}`, ['u_u', 'u_wqkv']);

    // 8. Parameterized DH4-MRT RelPos / 2D-Loxo MHA (supports d_h in {4, 8, 12, 16})
    const attnOuts = Array.from({ length: dh4 }, (_, m) => `layout(location=${m}) out vec4 out_o${m};`).join('\n');
    const attnLoadQ = Array.from({ length: dh4 }, (_, m) => `  vec4 qi${m} = texelFetch(u_q, ivec2(sq_i, row0 + ${m}), 0);`).join('\n');
    const attnInitAcc = Array.from({ length: dh4 }, (_, m) => `  vec4 acc${m} = vec4(0.0);`).join('\n');
    const attnLoadK = Array.from({ length: dh4 }, (_, m) => `    vec4 kj${m} = texelFetch(u_k, ivec2(j, row0 + ${m}), 0);`).join('\n');
    const attnSdot = Array.from({ length: dh4 }, (_, m) => `dot(qi${m}, kj${m})`).join(' + ');
    const attnKnorm = Array.from({ length: dh4 }, (_, m) => `dot(kj${m}, kj${m})`).join(' + ');
    const attnLoadV = Array.from({ length: dh4 }, (_, m) => `    vec4 vj${m} = texelFetch(u_v, ivec2(j, row0 + ${m}), 0);`).join('\n');
    const attnUpdAcc = Array.from({ length: dh4 }, (_, m) => `    acc${m} = acc${m} * alpha + vj${m} * beta;`).join('\n');
    const attnEmit = Array.from({ length: dh4 }, (_, m) => `  out_o${m} = acc${m} * invl;`).join('\n');
    this.pAttn = this._makeProg(`${HDR}
uniform sampler2D u_q;
uniform sampler2D u_k;
uniform sampler2D u_v;
uniform sampler2D u_rel;
uniform sampler2D u_loxo;
${attnOuts}
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq_i = fc.x;
  int b = fc.y / H_DIM;
  int h = fc.y - b * H_DIM;
  int row0 = b * DA4_DIM + h * DH4_DIM;
${attnLoadQ}
  const float INV_SDH = 1.0 / sqrt(float(DH_DIM));
#if USE_LOXO == 1
  vec2 lx = texelFetch(u_loxo, ivec2(h, 0), 0).xy;
  float eta = lx.x, del = lx.y;
#else
  int relRow = h * N_DIM + sq_i;
#endif
  float m = -1e30;
  float l = 0.0;
${attnInitAcc}
  for (int j = 0; j < N_DIM; ++j) {
${attnLoadK}
    float sdot = ${attnSdot};
    int j4 = j >> 2;
    int jc = j & 3;
    float sc;
#if USE_LOXO == 1
    float d2d = texelFetch(u_rel, ivec2(j4, sq_i), 0)[jc];
    if (d2d == 0.0) {
      sc = sdot * INV_SDH;
    } else {
      float Nj = sqrt(${attnKnorm} + 1e-12);
      float uj = clamp(kj0.x / Nj, -0.999999, 0.999999);
      float phi = min(eta * d2d, 8.0);
      float e1 = exp(-phi), e2 = e1 * e1;
      float i1pe2 = 1.0 / (1.0 + e2);
      float tt = (1.0 - e2) * i1pe2;
      float ss = (2.0 * e1) * i1pe2;
      float id = 1.0 / (1.0 + uj * tt);
      float Mv = ((uj + tt) * id) * (Nj * qi0.x) + (ss * id) * (sdot - qi0.x * kj0.x);
      float Karg = 0.5 * ((1.0 + e2) + uj * (1.0 - e2));
      sc = Mv * INV_SDH - del * d2d + log(Karg);
    }
#else
    float er = texelFetch(u_rel, ivec2(j4, relRow), 0)[jc];
    sc = sdot * INV_SDH + er;
#endif
${attnLoadV}
    float m_new = max(m, sc);
    float alpha = exp(m - m_new);
    float beta = exp(sc - m_new);
${attnUpdAcc}
    l = l * alpha + beta;
    m = m_new;
  }
  float invl = 1.0 / l;
${attnEmit}
}`, ['u_q', 'u_k', 'u_v', 'u_rel', 'u_loxo']);

    // 9. W_o Projection (reads DH4-MRT Attn0..dh4-1) + Add PW Branch -> Ysp (W=N, H=B*Hs)
    const woUnifs = Array.from({ length: dh4 }, (_, m) => `uniform sampler2D u_o${m};`).join('\n');
    const woBody = Array.from({ length: dh4 }, (_, m) =>
      `    vec4 ov${m} = texelFetch(u_o${m}, ivec2(sq, bh + h), 0);\n` +
      `    int c${m} = (h * DH4_DIM + ${m}) * 3;\n` +
      `    acc.x += dot(texelFetch(u_wo, ivec2(c${m} + 0, ho), 0), ov${m});\n` +
      `    acc.y += dot(texelFetch(u_wo, ivec2(c${m} + 1, ho), 0), ov${m});\n` +
      `    acc.z += dot(texelFetch(u_wo, ivec2(c${m} + 2, ho), 0), ov${m});`
    ).join('\n');
    const woSamplers = [...Array.from({ length: dh4 }, (_, m) => `u_o${m}`), 'u_pw', 'u_wo'];
    this.pWoAdd = this._makeProg(`${HDR}
${woUnifs}
uniform sampler2D u_pw;
uniform sampler2D u_wo;
layout(location=0) out vec4 out_y;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int ho = fc.y - b * HS_DIM;
  int bh = b * H_DIM;
  vec3 acc = texelFetch(u_pw, fc, 0).xyz;
  for (int h = 0; h < H_DIM; ++h) {
${woBody}
  }
  out_y = vec4(acc, 0.0);
}`, woSamplers);

    // 10. 1-Pass 2-MRT Channel Mean & Std Pool across N sites (W=1, H=B*Hs)
    this.pPoolStats = this._makeProg(`${HDR}
uniform sampler2D u_src;
layout(location=0) out vec4 out_mu;
layout(location=1) out vec4 out_std;
void main() {
  int y = int(gl_FragCoord.y);
  vec3 mu = vec3(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) mu += texelFetch(u_src, ivec2(sq, y), 0).xyz;
  mu /= float(N_DIM);
  vec3 vr = vec3(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) {
    vec3 df = texelFetch(u_src, ivec2(sq, y), 0).xyz - mu;
    vr += df * df;
  }
  out_mu  = vec4(mu, 0.0);
  out_std = vec4(sqrt(vr / float(N_DIM) + vec3(1e-6)), 0.0);
}`, ['u_src']);

    // 11. SE Layer 1 (W=ser4, H=B)
    this.pSe1 = this._makeProg(`${HDR}
uniform sampler2D u_mu;
uniform sampler2D u_std;
uniform sampler2D u_se1;
layout(location=0) out vec4 out_h;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int r4 = fc.x, b = fc.y;
  int r0 = r4 * 4;
  int bh = b * HS_DIM;
  vec4 acc = vec4(0.0);
  for (int t = 0; t < 4; ++t) {
    int r = r0 + t;
    if (r >= SER_DIM) continue;
    float s = texelFetch(u_se1, ivec2(2 * HS_DIM, r), 0).x;
    for (int h = 0; h < HS_DIM; ++h) {
      vec3 pm = texelFetch(u_mu,  ivec2(0, bh + h), 0).xyz;
      vec3 ps = texelFetch(u_std, ivec2(0, bh + h), 0).xyz;
      s += dot(texelFetch(u_se1, ivec2(h, r), 0).xyz, pm)
         + dot(texelFetch(u_se1, ivec2(HS_DIM + h, r), 0).xyz, ps);
    }
    acc[t] = my_silu(s);
  }
  out_h = acc;
}`, ['u_mu', 'u_std', 'u_se1']);

    // 12. SE Layer 2 (W=2, H=B*Hs: x=0 2*sig(gam), x=1 beta)
    this.pSe2 = this._makeProg(`${HDR}
uniform sampler2D u_seh;
uniform sampler2D u_se2;
layout(location=0) out vec4 out_gb;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x;
  int b = fc.y / HS_DIM;
  int h = fc.y - b * HS_DIM;
  int base = col * D_DIM + h * 3;
  vec3 acc = vec3(
    texelFetch(u_se2, ivec2(SER4_DIM, base + 0), 0).x,
    texelFetch(u_se2, ivec2(SER4_DIM, base + 1), 0).x,
    texelFetch(u_se2, ivec2(SER4_DIM, base + 2), 0).x
  );
  for (int r4 = 0; r4 < SER4_DIM; ++r4) {
    vec4 hv = texelFetch(u_seh, ivec2(r4, b), 0);
    acc.x += dot(texelFetch(u_se2, ivec2(r4, base + 0), 0), hv);
    acc.y += dot(texelFetch(u_se2, ivec2(r4, base + 1), 0), hv);
    acc.z += dot(texelFetch(u_se2, ivec2(r4, base + 2), 0), hv);
  }
  if (col == 0) acc = vec3(2.0 * my_sig(acc.x), 2.0 * my_sig(acc.y), 2.0 * my_sig(acc.z));
  out_gb = vec4(acc, 0.0);
}`, ['u_seh', 'u_se2']);

    // 13. Fused 2-MRT SE + Spatial Update + Next MLP Scale -> (X_next, U_mlp) (W=N, H=B*Hs)
    this.pSpatialUpd = this._makeProg(`${HDR}
uniform sampler2D u_x;
uniform sampler2D u_ysp;
uniform sampler2D u_segb;
uniform sampler2D u_sched;
uniform int u_k;
layout(location=0) out vec4 out_x;
layout(location=1) out vec4 out_u;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int b = fc.y / HS_DIM;
  int h = fc.y - b * HS_DIM;
  vec3 xv = texelFetch(u_x, fc, 0).xyz;
  vec3 yv = texelFetch(u_ysp, fc, 0).xyz;
  vec3 sc = texelFetch(u_segb, ivec2(0, fc.y), 0).xyz;
  vec3 bt = texelFetch(u_segb, ivec2(1, fc.y), 0).xyz;
  yv = yv * sc + bt;
  vec3 flq = texelFetch(u_sched, ivec2(h, u_k), 0).xyz;
  vec3 xn;
  vec3 un = vec3(0.0);
#if CTRL_TYPE == 13
  float ch = texelFetch(u_sched, ivec2(h, 2 * K_DIM), 0).w;
  xn = poincare_upd(xv, flq * yv, ch);
  vec3 gm = texelFetch(u_sched, ivec2(h, 2 * K_DIM + 1), 0).xyz;
  float smk = texelFetch(u_sched, ivec2(0, 2 * K_DIM + 5 + u_k), 0).y;
  un = xn * (smk * gm);
#elif CTRL_TYPE == 12
  xn = mobius_upd(xv, flq * yv);
  vec3 gm = texelFetch(u_sched, ivec2(h, 2 * K_DIM + 1), 0).xyz;
  un = xn * gm;
#else
  xn = xv + flq * yv;
#endif
  out_x = vec4(xn, 0.0);
  out_u = vec4(un, 0.0);
}`, ['u_x', 'u_ysp', 'u_segb', 'u_sched'], ['u_k']);

    // 14. Fused 4-MRT SwiGLU Gate*Up -> Hact0..3 (W=N, H=B*dff16) -> 4x fewer u_u fetches!
    this.pSwiGlu1 = this._makeProg(`${HDR}
uniform sampler2D u_u;
uniform sampler2D u_wgu;
layout(location=0) out vec4 out_h0;
layout(location=1) out vec4 out_h1;
layout(location=2) out vec4 out_h2;
layout(location=3) out vec4 out_h3;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / DFF16_DIM;
  int j16 = fc.y - b * DFF16_DIM;
  int j0 = j16 * 16;
  int bh = b * HS_DIM;
  vec4 g0 = vec4(0.0), u0 = vec4(0.0);
  vec4 g1 = vec4(0.0), u1 = vec4(0.0);
  vec4 g2 = vec4(0.0), u2 = vec4(0.0);
  vec4 g3 = vec4(0.0), u3 = vec4(0.0);
  for (int hi = 0; hi < HS_DIM; ++hi) {
    vec3 v = texelFetch(u_u, ivec2(sq, bh + hi), 0).xyz;
    int base = j0;
    for (int t = 0; t < 4; ++t) {
      int ja = base + t;
      if (ja < DFF_DIM) {
        g0[t] += dot(texelFetch(u_wgu, ivec2(hi, ja), 0).xyz, v);
        u0[t] += dot(texelFetch(u_wgu, ivec2(hi, DFF_DIM + ja), 0).xyz, v);
      }
      int jb = base + 4 + t;
      if (jb < DFF_DIM) {
        g1[t] += dot(texelFetch(u_wgu, ivec2(hi, jb), 0).xyz, v);
        u1[t] += dot(texelFetch(u_wgu, ivec2(hi, DFF_DIM + jb), 0).xyz, v);
      }
      int jc = base + 8 + t;
      if (jc < DFF_DIM) {
        g2[t] += dot(texelFetch(u_wgu, ivec2(hi, jc), 0).xyz, v);
        u2[t] += dot(texelFetch(u_wgu, ivec2(hi, DFF_DIM + jc), 0).xyz, v);
      }
      int jd = base + 12 + t;
      if (jd < DFF_DIM) {
        g3[t] += dot(texelFetch(u_wgu, ivec2(hi, jd), 0).xyz, v);
        u3[t] += dot(texelFetch(u_wgu, ivec2(hi, DFF_DIM + jd), 0).xyz, v);
      }
    }
  }
  out_h0 = vec4(my_silu(g0.x)*u0.x, my_silu(g0.y)*u0.y, my_silu(g0.z)*u0.z, my_silu(g0.w)*u0.w);
  out_h1 = vec4(my_silu(g1.x)*u1.x, my_silu(g1.y)*u1.y, my_silu(g1.z)*u1.z, my_silu(g1.w)*u1.w);
  out_h2 = vec4(my_silu(g2.x)*u2.x, my_silu(g2.y)*u2.y, my_silu(g2.z)*u2.z, my_silu(g2.w)*u2.w);
  out_h3 = vec4(my_silu(g3.x)*u3.x, my_silu(g3.y)*u3.y, my_silu(g3.z)*u3.z, my_silu(g3.w)*u3.w);
}`, ['u_u', 'u_wgu']);

    // 15. Fused 2-MRT W_dn + MLP Update + Next Spatial/Final Scale -> (X_next, U_next) (W=N, H=B*Hs)
    this.pMlpUpd = this._makeProg(`${HDR}
uniform sampler2D u_x;
uniform sampler2D u_h0;
uniform sampler2D u_h1;
uniform sampler2D u_h2;
uniform sampler2D u_h3;
uniform sampler2D u_wdn;
uniform sampler2D u_sched;
uniform sampler2D u_t0;
uniform int u_k;
layout(location=0) out vec4 out_x;
layout(location=1) out vec4 out_u;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS_DIM;
  int ho = fc.y - b * HS_DIM;
  int bj = b * DFF16_DIM;
  vec3 mm = vec3(0.0);
  for (int j16 = 0; j16 < DFF16_DIM; ++j16) {
    int y = bj + j16;
    int j4 = j16 * 4;
    vec4 h0 = texelFetch(u_h0, ivec2(sq, y), 0);
    int c0 = (j4 + 0) * 3;
    mm.x += dot(texelFetch(u_wdn, ivec2(c0 + 0, ho), 0), h0);
    mm.y += dot(texelFetch(u_wdn, ivec2(c0 + 1, ho), 0), h0);
    mm.z += dot(texelFetch(u_wdn, ivec2(c0 + 2, ho), 0), h0);
    if (j4 + 1 < DFF4_DIM) {
      vec4 h1 = texelFetch(u_h1, ivec2(sq, y), 0);
      int c1 = (j4 + 1) * 3;
      mm.x += dot(texelFetch(u_wdn, ivec2(c1 + 0, ho), 0), h1);
      mm.y += dot(texelFetch(u_wdn, ivec2(c1 + 1, ho), 0), h1);
      mm.z += dot(texelFetch(u_wdn, ivec2(c1 + 2, ho), 0), h1);
    }
    if (j4 + 2 < DFF4_DIM) {
      vec4 h2 = texelFetch(u_h2, ivec2(sq, y), 0);
      int c2 = (j4 + 2) * 3;
      mm.x += dot(texelFetch(u_wdn, ivec2(c2 + 0, ho), 0), h2);
      mm.y += dot(texelFetch(u_wdn, ivec2(c2 + 1, ho), 0), h2);
      mm.z += dot(texelFetch(u_wdn, ivec2(c2 + 2, ho), 0), h2);
    }
    if (j4 + 3 < DFF4_DIM) {
      vec4 h3 = texelFetch(u_h3, ivec2(sq, y), 0);
      int c3 = (j4 + 3) * 3;
      mm.x += dot(texelFetch(u_wdn, ivec2(c3 + 0, ho), 0), h3);
      mm.y += dot(texelFetch(u_wdn, ivec2(c3 + 1, ho), 0), h3);
      mm.z += dot(texelFetch(u_wdn, ivec2(c3 + 2, ho), 0), h3);
    }
  }
  vec3 xv = texelFetch(u_x, fc, 0).xyz;
  vec3 flq = texelFetch(u_sched, ivec2(ho, K_DIM + u_k), 0).xyz;
  vec3 xn;
  vec3 un = vec3(0.0);
#if CTRL_TYPE == 13
  float ch = texelFetch(u_sched, ivec2(ho, 2 * K_DIM), 0).w;
  xn = poincare_upd(xv, flq * mm, ch);
  if (u_k + 1 < K_DIM) {
    vec3 ga = texelFetch(u_sched, ivec2(ho, 2 * K_DIM), 0).xyz;
    float san = texelFetch(u_sched, ivec2(0, 2 * K_DIM + 5 + u_k + 1), 0).x;
    un = xn * (san * ga);
  } else {
    vec3 gf = texelFetch(u_sched, ivec2(ho, 2 * K_DIM + 2), 0).xyz;
    un = xn * gf;
  }
#elif CTRL_TYPE == 12
  vec3 t0 = texelFetch(u_t0, fc, 0).xyz;
  xn = mobius_upd(xv, flq * mm + t0);
  int gRow = (u_k + 1 < K_DIM) ? (2 * K_DIM) : (2 * K_DIM + 2);
  un = xn * texelFetch(u_sched, ivec2(ho, gRow), 0).xyz;
#else
  xn = xv + flq * mm;
#endif
  out_x = vec4(xn, 0.0);
  out_u = vec4(un, 0.0);
}`, ['u_x', 'u_h0', 'u_h1', 'u_h2', 'u_h3', 'u_wdn', 'u_sched', 'u_t0'], ['u_k']);

    // 16. Value + Aux Readout (W=4, H=B)
    this.pValAux = this._makeProg(`${HDR}
uniform sampler2D u_mu;
uniform sampler2D u_std;
uniform sampler2D u_gap;
uniform sampler2D u_valw;
uniform sampler2D u_vwdl2;
uniform sampler2D u_polw;
layout(location=0) out vec4 out_aux;
float eval_feat_row(int r, int b) {
  int bh = b * HS_DIM;
  float s = texelFetch(u_valw, ivec2(2 * HS_DIM + CIN4_DIM, r), 0).x;
  for (int h = 0; h < HS_DIM; ++h) {
    vec3 gm = texelFetch(u_mu,  ivec2(0, bh + h), 0).xyz;
    vec3 gs = texelFetch(u_std, ivec2(0, bh + h), 0).xyz;
    s += dot(texelFetch(u_valw, ivec2(h, r), 0).xyz, gm)
       + dot(texelFetch(u_valw, ivec2(HS_DIM + h, r), 0).xyz, gs);
  }
  for (int c4 = 0; c4 < CIN4_DIM; ++c4) {
    s += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, r), 0), texelFetch(u_gap, ivec2(c4, b), 0));
  }
  return s;
}
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x, b = fc.y;
  int bh = b * HS_DIM;
  if (col == 0) {
    float val = 0.0, mar = 0.0, pass_lg = 0.0;
#if VAL_MODE == 0
    val = my_tanh(eval_feat_row(0, b));
    mar = my_tanh(eval_feat_row(1, b));
#elif VAL_MODE == 1
    vec3 z = vec3(eval_feat_row(0, b), eval_feat_row(1, b), eval_feat_row(2, b));
    float mx = max(z.x, max(z.y, z.z));
    vec3 e = exp(z - vec3(mx));
    float inv = 1.0 / (e.x + e.y + e.z);
    val = (e.x - e.z) * inv;
    mar = e.y * inv;
#else
    vec4 hv[4];
    for (int j4 = 0; j4 < 4; ++j4) {
      vec4 v = vec4(0.0);
      for (int t = 0; t < 4; ++t) {
        int j = j4 * 4 + t;
        if (j < VAL_HID) v[t] = my_silu(eval_feat_row(j, b));
      }
      hv[j4] = v;
    }
    vec3 z = vec3(0.0);
    for (int k = 0; k < 3; ++k) {
      float acc = texelFetch(u_vwdl2, ivec2(4, k), 0).x;
      for (int j4 = 0; j4 < 4; ++j4) acc += dot(texelFetch(u_vwdl2, ivec2(j4, k), 0), hv[j4]);
      z[k] = acc;
    }
    float mx = max(z.x, max(z.y, z.z));
    vec3 e = exp(z - vec3(mx));
    float inv = 1.0 / (e.x + e.y + e.z);
    val = (e.x - e.z) * inv;
    mar = e.y * inv;
#endif
#if POL_MODE == 1
    pass_lg = texelFetch(u_polw, ivec2(0, 18), 0).y;
    for (int h = 0; h < HS_DIM; ++h)
      pass_lg += dot(texelFetch(u_polw, ivec2(h, 17), 0).xyz, texelFetch(u_mu, ivec2(0, bh + h), 0).xyz);
    for (int c4 = 0; c4 < CIN4_DIM; ++c4)
      pass_lg += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 28), 0), texelFetch(u_gap, ivec2(c4, b), 0));
#endif
    out_aux = vec4(val, mar, pass_lg, 0.0);
    return;
  }
#if POL_MODE == 2
  if (col == 1 && N_PROMO > 0) {
    out_aux = vec4(eval_feat_row(16, b), eval_feat_row(17, b), eval_feat_row(18, b), eval_feat_row(19, b));
    return;
  }
  out_aux = vec4(0.0);
#else
  if (col == 1 || col == 2) {
    int r0 = (col - 1) * 4;
    vec4 cv = vec4(0.0);
    for (int t = 0; t < 4; ++t) {
      int r = r0 + t;
      if (r >= POL_RANK) continue;
      float acc = 0.0;
      for (int h = 0; h < HS_DIM; ++h)
        acc += dot(texelFetch(u_polw, ivec2(h, 9 + r), 0).xyz, texelFetch(u_mu, ivec2(0, bh + h), 0).xyz);
      for (int c4 = 0; c4 < CIN4_DIM; ++c4)
        acc += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 20 + r), 0), texelFetch(u_gap, ivec2(c4, b), 0));
      cv[t] = acc;
    }
    out_aux = cv;
    return;
  }
  out_aux = vec4(0.0);
#endif
}`, ['u_mu', 'u_std', 'u_gap', 'u_valw', 'u_vwdl2', 'u_polw']);

    // 17. Final Output Readout Shader (single PBO/readPixels DMA)
    if (s.policy_mode === 2) {
      this.pOut = this._makeProg(`${HDR}
uniform sampler2D u_scur;
uniform sampler2D u_polw;
uniform sampler2D u_aux;
layout(location=0) out vec4 out_res;
float dot_row(int sq, int bh, int prow) {
  float s = 0.0;
  for (int h = 0; h < HS_DIM; ++h)
    s += dot(texelFetch(u_polw, ivec2(h, prow), 0).xyz, texelFetch(u_scur, ivec2(sq, bh + h), 0).xyz);
  return s;
}
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x;
  int b = fc.y >> 6;
  int sq = fc.y & 63;
  int bh = b * HS_DIM;
  if (col < 4) {
    int r0 = col * 4;
    out_res = vec4(dot_row(sq,bh,r0), dot_row(sq,bh,r0+1), dot_row(sq,bh,r0+2), dot_row(sq,bh,r0+3));
  } else if (col < 8) {
    int r0 = 16 + (col - 4) * 4;
    out_res = vec4(dot_row(sq,bh,r0), dot_row(sq,bh,r0+1), dot_row(sq,bh,r0+2), dot_row(sq,bh,r0+3));
  } else if (col == 8) {
    vec4 av = texelFetch(u_aux, ivec2(0, b), 0);
    out_res = vec4(dot_row(sq, bh, 32), dot_row(sq, bh, 33), av.x, av.y);
  } else if (col == 9) {
    out_res = vec4(dot_row(sq,bh,34), dot_row(sq,bh,35), dot_row(sq,bh,36), dot_row(sq,bh,37));
  } else if (col == 10) {
    vec4 gp = texelFetch(u_aux, ivec2(1, b), 0);
    out_res = gp + vec4(dot_row(sq,bh,38), dot_row(sq,bh,39), dot_row(sq,bh,40), dot_row(sq,bh,41));
  } else {
    out_res = vec4(0.0);
  }
}`, ['u_scur', 'u_polw', 'u_aux']);
    } else {
      this.pOut = this._makeProg(`${HDR}
uniform sampler2D u_scur;
uniform sampler2D u_polw;
uniform sampler2D u_aux;
layout(location=0) out vec4 out_res;
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int x = fc.x, b = fc.y;
  if (x == N4_DIM) {
    vec4 av = texelFetch(u_aux, ivec2(0, b), 0);
    out_res = vec4(av.z, av.x, av.y, 0.0);
    return;
  }
  int bh = b * HS_DIM;
  vec4 c0 = texelFetch(u_aux, ivec2(1, b), 0);
  vec4 c1 = texelFetch(u_aux, ivec2(2, b), 0);
  float bpol = texelFetch(u_polw, ivec2(0, 18), 0).x;
  vec4 res = vec4(0.0);
  for (int t = 0; t < 4; ++t) {
    int sq = x * 4 + t;
    if (sq >= N_DIM) continue;
    float v = bpol;
    for (int h = 0; h < HS_DIM; ++h) {
      vec3 sv = texelFetch(u_scur, ivec2(sq, bh + h), 0).xyz;
      v += dot(texelFetch(u_polw, ivec2(h, 0), 0).xyz, sv);
      for (int r = 0; r < POL_RANK; ++r) {
        float cr = (r < 4) ? c0[r] : c1[r - 4];
        v += dot(texelFetch(u_polw, ivec2(h, 1 + r), 0).xyz, sv) * cr;
      }
    }
    res[t] = v;
  }
  out_res = res;
}`, ['u_scur', 'u_polw', 'u_aux']);
    }
  }

  _uploadStaticTextures() {
    const s = this.sp;
    const mem = this.wasm.memory.buffer;
    const f32 = (id, len) => new Float32Array(mem, this.wasm.wasm_get_ptr(id), len);
    const wWin = s.C_in4 + 1;
    const hRel = s.use_loxo_rel ? s.N : (s.H * s.N);
    const wSe1 = 2 * s.Hs + 1;
    const wSe2 = s.ser4 + 1;
    const hSch = 3 * s.K + 6;
    const wVw  = 2 * s.Hs + s.C_in4 + 1;

    this.tWin   = this._makeTexF32(wWin,       s.D,        f32(0,  wWin * s.D * 4));
    this.tDw5   = this._makeTexF32(25,         s.Hs,       f32(1,  25 * s.Hs * 4));
    this.tWpw   = this._makeTexF32(s.Hs * 3,   s.Hs,       f32(2,  s.Hs * 3 * s.Hs * 4));
    this.tWqkv  = this._makeTexF32(s.Hs,       3 * s.Da,   f32(3,  s.Hs * 3 * s.Da * 4));
    this.tWo    = this._makeTexF32(s.Da4 * 3,  s.Hs,       f32(4,  s.Da4 * 3 * s.Hs * 4));
    this.tRel   = this._makeTexF32(s.N4,       hRel,       f32(5,  s.N4 * hRel * 4));
    this.tLoxo  = this._makeTexF32(s.H,        1,          f32(6,  s.H * 4));
    this.tSe1   = this._makeTexF32(wSe1,       s.se_r,     f32(7,  wSe1 * s.se_r * 4));
    this.tSe2   = this._makeTexF32(wSe2,       2 * s.D,    f32(8,  wSe2 * 2 * s.D * 4));
    this.tWgu   = this._makeTexF32(s.Hs,       2 * s.d_ff, f32(9,  s.Hs * 2 * s.d_ff * 4));
    this.tWdn   = this._makeTexF32(s.dff4 * 3, s.Hs,       f32(10, s.dff4 * 3 * s.Hs * 4));
    this.tSched = this._makeTexF32(s.Hs,       hSch,       f32(11, s.Hs * hSch * 4));
    this.tPolW  = this._makeTexF32(s.Hs,       48,         f32(12, s.Hs * 48 * 4));
    this.tValW  = this._makeTexF32(wVw,        32,         f32(13, wVw * 32 * 4));
    this.tVwdl2 = this._makeTexF32(5,          3,          f32(14, 5 * 3 * 4));
  }

  _allocDynamicBuffers() {
    const gl = this.gl;
    const s = this.sp;
    const B = this.maxB;
    this.tPlanes  = this._makeTexF32(s.N,     B * s.C_in4, null);
    this.tGap     = this._makeTexF32(s.C_in4, B,           null);
    this.tXA      = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tXB      = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tT0      = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tU       = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tDwOut   = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tPwOut   = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tQ       = this._makeTexF32(s.N,     B * s.Da4,   null);
    this.tK       = this._makeTexF32(s.N,     B * s.Da4,   null);
    this.tV       = this._makeTexF32(s.N,     B * s.Da4,   null);
    this.tAttns   = Array.from({ length: s.dh4 }, () => this._makeTexF32(s.N, B * s.H, null));
    this.tYsp     = this._makeTexF32(s.N,     B * s.Hs,    null);
    this.tPoolMu  = this._makeTexF32(1,       B * s.Hs,    null);
    this.tPoolStd = this._makeTexF32(1,       B * s.Hs,    null);
    this.tSeH     = this._makeTexF32(s.ser4,  B,           null);
    this.tSeGb    = this._makeTexF32(2,       B * s.Hs,    null);
    this.tH0      = this._makeTexF32(s.N,     B * s.dff16, null);
    this.tH1      = this._makeTexF32(s.N,     B * s.dff16, null);
    this.tH2      = this._makeTexF32(s.N,     B * s.dff16, null);
    this.tH3      = this._makeTexF32(s.N,     B * s.dff16, null);
    this.tValAux  = this._makeTexF32(4,       B,           null);

    this.outW = (s.policy_mode === 2) ? 12 : (s.N4 + 1);
    this.outHMult = (s.policy_mode === 2) ? 64 : 1;
    this.tOut = this._makeTexF32(this.outW, B * this.outHMult, null);

    this.fStem    = this._makeFbo([this.tXA, this.tT0, this.tU]);
    this.fGap     = this._makeFbo([this.tGap]);
    if (!this.fusedScale) {
      this.tRms = this._makeTexF32(s.N, B, null);
      this.fRms = this._makeFbo([this.tRms]);
      this.fU   = this._makeFbo([this.tU]);
    }
    this.fDw      = this._makeFbo([this.tDwOut]);
    this.fPw      = this._makeFbo([this.tPwOut]);
    this.fQkv     = this._makeFbo([this.tQ, this.tK, this.tV]);
    this.fAttn    = this._makeFbo(this.tAttns);
    this.fYsp     = this._makeFbo([this.tYsp]);
    this.fPool    = this._makeFbo([this.tPoolMu, this.tPoolStd]);
    this.fSeH     = this._makeFbo([this.tSeH]);
    this.fSeGb    = this._makeFbo([this.tSeGb]);
    this.fXA_U    = this._makeFbo([this.tXA, this.tU]);
    this.fXB_U    = this._makeFbo([this.tXB, this.tU]);
    this.fHact    = this._makeFbo([this.tH0, this.tH1, this.tH2, this.tH3]);
    this.fValAux  = this._makeFbo([this.tValAux]);
    this.fOut     = this._makeFbo([this.tOut]);

    // Double-buffered PBOs for 2-wave async CPU<->GPU pipelining!
    const pboBytes = B * this.outHMult * this.outW * 16;
    this.pbos = [gl.createBuffer(), gl.createBuffer()];
    for (let i = 0; i < 2; ++i) {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[i]);
      gl.bufferData(gl.PIXEL_PACK_BUFFER, pboBytes, gl.STREAM_READ);
    }
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    this.supportsAsync = true;
  }

  _ensureViews() {
    const buf = this.wasm.memory.buffer;
    if (this._memBuf !== buf) {
      this._memBuf = buf;
      const s = this.sp;
      this._planesView = new Float32Array(buf, this.wasm.wasm_get_ptr(101), this.maxB * s.C_in4 * s.N * 4);
      this._outView    = new Float32Array(buf, this.wasm.wasm_get_ptr(102), this.maxB * this.outHMult * this.outW * 4);
    }
  }

  _dispatchForward(B) {
    const gl = this.gl;
    const s = this.sp;
    this._ensureViews();

    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, this.tPlanes);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, s.N, B * s.C_in4, gl.RGBA, gl.FLOAT, this._planesView, 0);

    // 1. Fused 3-MRT Stem (writes tXA, tT0, and pre-scaled tU for tick 0!) + Gap
    this._draw(this.fStem, s.N, B * s.Hs, this.pStem);
    this._bind(0, this.tPlanes);
    this._bind(1, this.tWin);
    this._bind(2, this.tSched);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fGap, s.C_in4, B, this.pGap);
    this._bind(0, this.tPlanes);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    let xTex = this.tXA, xFbo = this.fXA_U;
    let altTex = this.tXB, altFbo = this.fXB_U;

    const runRmsScale = (mode) => {
      this._draw(this.fRms, s.N, B, this.pRms);
      this._bind(0, xTex);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      this._draw(this.fU, s.N, B * s.Hs, this.pScale);
      this._bind(0, xTex);
      this._bind(1, this.tSched);
      this._bind(2, this.tRms);
      gl.uniform1i(this.pScale.locs.u_mode, mode);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
    };

    if (!this.fusedScale) runRmsScale(0);

    // 2. K weight-tied ticks
    for (let k = 0; k < s.K; ++k) {
      if (!this.fusedScale && k > 0) runRmsScale(0);

      // DW5
      this._draw(this.fDw, s.N, B * s.Hs, this.pDw5);
      this._bind(0, this.tU);
      this._bind(1, this.tDw5);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // PW
      this._draw(this.fPw, s.N, B * s.Hs, this.pPw);
      this._bind(0, this.tDwOut);
      this._bind(1, this.tWpw);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // 3-MRT QKV
      this._draw(this.fQkv, s.N, B * s.Da4, this.pQkv);
      this._bind(0, this.tU);
      this._bind(1, this.tWqkv);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // 2-MRT Attention
      this._draw(this.fAttn, s.N, B * s.H, this.pAttn);
      this._bind(0, this.tQ);
      this._bind(1, this.tK);
      this._bind(2, this.tV);
      this._bind(3, this.tRel);
      this._bind(4, this.tLoxo);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Wo + Add PW
      this._draw(this.fYsp, s.N, B * s.Hs, this.pWoAdd);
      for (let m = 0; m < s.dh4; ++m) this._bind(m, this.tAttns[m]);
      this._bind(s.dh4, this.tPwOut);
      this._bind(s.dh4 + 1, this.tWo);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // 1-Pass 2-MRT PoolStats
      this._draw(this.fPool, 1, B * s.Hs, this.pPoolStats);
      this._bind(0, this.tYsp);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // SE1 + SE2
      this._draw(this.fSeH, s.ser4, B, this.pSe1);
      this._bind(0, this.tPoolMu);
      this._bind(1, this.tPoolStd);
      this._bind(2, this.tSe1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      this._draw(this.fSeGb, 2, B * s.Hs, this.pSe2);
      this._bind(0, this.tSeH);
      this._bind(1, this.tSe2);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Fused 2-MRT Spatial Update + MLP Scale
      this._draw(altFbo, s.N, B * s.Hs, this.pSpatialUpd);
      this._bind(0, xTex);
      this._bind(1, this.tYsp);
      this._bind(2, this.tSeGb);
      this._bind(3, this.tSched);
      gl.uniform1i(this.pSpatialUpd.locs.u_k, k);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      [xTex, altTex] = [altTex, xTex];
      [xFbo, altFbo] = [altFbo, xFbo];

      if (!this.fusedScale) runRmsScale(1);

      // 4-MRT SwiGLU
      this._draw(this.fHact, s.N, B * s.dff16, this.pSwiGlu1);
      this._bind(0, this.tU);
      this._bind(1, this.tWgu);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Fused 2-MRT MLP Update + Next Spatial/Final Scale
      this._draw(altFbo, s.N, B * s.Hs, this.pMlpUpd);
      this._bind(0, xTex);
      this._bind(1, this.tH0);
      this._bind(2, this.tH1);
      this._bind(3, this.tH2);
      this._bind(4, this.tH3);
      this._bind(5, this.tWdn);
      this._bind(6, this.tSched);
      this._bind(7, this.tT0);
      gl.uniform1i(this.pMlpUpd.locs.u_k, k);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      [xTex, altTex] = [altTex, xTex];
      [xFbo, altFbo] = [altFbo, xFbo];
    }

    // 3. Final Readout (tU already holds S_cur for fusedScale!)
    if (!this.fusedScale) runRmsScale(2);

    this._draw(this.fPool, 1, B * s.Hs, this.pPoolStats);
    this._bind(0, this.tU);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fValAux, 4, B, this.pValAux);
    this._bind(0, this.tPoolMu);
    this._bind(1, this.tPoolStd);
    this._bind(2, this.tGap);
    this._bind(3, this.tValW);
    this._bind(4, this.tVwdl2);
    this._bind(5, this.tPolW);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fOut, this.outW, B * this.outHMult, this.pOut);
    this._bind(0, this.tU);
    this._bind(1, this.tPolW);
    this._bind(2, this.tValAux);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  }

  // Synchronous batch eval (used for parity verification & small batches)
  evalBatch(B) {
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    this._dispatchForward(B);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.readPixels(0, 0, this.outW, B * this.outHMult, gl.RGBA, gl.FLOAT, this._outView, 0);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    this.wasm.wasm_unpack_gpu_readback(B);
  }

  // Non-blocking async GPU submit into PBO[slot] for 2-wave CPU<->GPU pipelining!
  submitAsync(slot, B) {
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    slot &= 1;
    this._dispatchForward(B);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[slot]);
    gl.readPixels(0, 0, this.outW, B * this.outHMult, gl.RGBA, gl.FLOAT, 0);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.flush();
  }

  // Complete async PBO[slot] readback into WASM memory and unpack!
  finishAsync(slot, B) {
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    slot &= 1;
    this._ensureViews();
    const len = B * this.outHMult * this.outW * 4;
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[slot]);
    gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, this._outView, 0, len);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    this.wasm.wasm_unpack_gpu_readback(B);
  }
}
