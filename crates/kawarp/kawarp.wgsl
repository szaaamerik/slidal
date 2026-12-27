@group(0) @binding(0) var artwork: texture_2d<f32>;
@group(0) @binding(1) var linear_clamp: sampler;
@group(0) @binding(2) var<uniform> params: vec4f;
@group(0) @binding(3) var incoming: texture_2d<f32>;

struct Vertex {
    @builtin(position) position: vec4f,
    @location(0) uv: vec2f,
    @location(1) @interpolate(flat) pass_index: u32,
}

@vertex
fn fullscreen(@builtin(vertex_index) i: u32, @builtin(instance_index) pass_index: u32) -> Vertex {
    let uv = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
    return Vertex(vec4f(uv * vec2f(2, -2) + vec2f(-1, 1), 0, 1), uv, pass_index);
}

fn sample_art(uv: vec2f) -> vec3f {
    return textureSampleLevel(artwork, linear_clamp, uv, 0).rgb;
}

@fragment
fn prepare(v: Vertex) -> @location(0) vec4f {
    if v.pass_index == 0u {
        let color = sample_art(v.uv);
        let dark = 1.0 - smoothstep(0.0, 0.5, dot(color, vec3f(0.299, 0.587, 0.114)));
        return vec4f(mix(color, vec3f(0.157, 0.157, 0.235), dark * 0.15), 1);
    }
    let d = vec2f(1, -1) * ((f32(v.pass_index) - 0.5) / 128.0);
    let sum = sample_art(v.uv + d.xx) + sample_art(v.uv + d.xy)
            + sample_art(v.uv + d.yx) + sample_art(v.uv + d.yy);
    return vec4f(sum * 0.25, 1);
}

fn lattice(p: vec2f) -> f32 {
    let q = fract(p * vec2f(123.34, 456.21));
    let r = q + dot(q, q + 45.32);
    return fract(r.x * r.y);
}

fn noise(p: vec2f) -> f32 {
    let k = floor(p);
    let w = smoothstep(vec2f(0), vec2f(1), fract(p));
    return mix(mix(lattice(k), lattice(k + vec2f(1, 0)), w.x),
               mix(lattice(k + vec2f(0, 1)), lattice(k + vec2f(1, 1)), w.x), w.y);
}

fn wave_field(uv: vec2f) -> vec4f {
    let time = params.y;
    let eased = smoothstep(0.0, 1.0, params.x);
    let busy = step(0.002, eased) * step(eased, 0.998);
    var p = uv * 3.0 + vec2f(0, time * 0.08);
    var amplitude = 0.5;
    var n = 0.0;
    for (var i = 0; i < 4; i++) {
        n += amplitude * noise(p);
        p = p * 2.03 + 17.1;
        amplitude *= 0.5;
    }
    let direction = vec2f(0.74, 0.26);
    let edge = dot(uv, direction) + sin(uv.y * 7.0 + time * 1.7) * 0.045 + (n - 0.47) * 0.16;
    let gap = edge - mix(-0.2, 1.2, eased);
    let ripple = sin(gap * 70.0 - time * 5.0) * exp(-abs(gap) * 7.0) * busy;
    let shift = direction * (exp(-abs(gap) * 9.0) * busy * 0.07 + ripple * 0.018);
    return vec4f(shift, gap, ripple);
}

@fragment
fn wave(v: Vertex) -> @location(0) vec4f {
    let field = wave_field(v.uv);
    let shift = field.xy;
    let gap = field.z;
    let ripple = field.w;
    let after = textureSampleLevel(incoming, linear_clamp, v.uv - shift, 0).rgb;
    let color = mix(after, sample_art(v.uv + shift), smoothstep(-0.03, 0.03, gap));
    return vec4f(color * (1.0 + ripple * 0.18) + exp(-abs(gap) * 30.0) * 0.12, 1);
}

@fragment
fn cover_wave(v: Vertex) -> @location(0) vec4f {
    let field = wave_field(v.uv);
    let distance = abs(field.z);
    let before = sample_art(v.uv + field.xy);
    let after = textureSampleLevel(incoming, linear_clamp, v.uv - field.xy, 0).rgb;
    let color = mix(after, before, smoothstep(-0.01, 0.01, field.z)) * (1.0 + field.w * 0.18);
    let shine = exp(-distance * 45.0) * 1.4 + exp(-distance * 8.0) * 0.25;
    let headroom = 1.0 - 0.65 * dot(color, vec3f(0.3, 0.6, 0.1));
    return vec4f(color + shine * 0.3 * headroom, 1);
}

fn permute(x: vec3f) -> vec3f {
    let p = ((x * 34.0) + 1.0) * x;
    return p - floor(p / 289.0) * 289.0;
}

fn simplex(v: vec2f) -> f32 {
    let c = vec4f(0.211324865405187, 0.366025403784439, -0.577350269189626, 0.024390243902439);
    let cell = floor(v + dot(v, c.yy));
    let a = v - cell + dot(cell, c.xx);
    let step1 = select(vec2f(0, 1), vec2f(1, 0), a.x > a.y);
    let b = a + c.xx - step1;
    let e = a + c.zz;
    let i = cell - floor(cell / 289.0) * 289.0;
    let p = permute(permute(i.y + vec3f(0, step1.y, 1)) + i.x + vec3f(0, step1.x, 1));
    var m = max(vec3f(0.5) - vec3f(dot(a,a), dot(b,b), dot(e,e)), vec3f(0));
    m = m * m;
    m = m * m;
    let x = 2.0 * fract(p * c.www) - 1.0;
    let h = abs(x) - 0.5;
    let g = x - floor(x + 0.5);
    m *= 1.79284291400159 - 0.85373472095314 * (g * g + h * h);
    return 130.0 * dot(m, g * vec3f(a.x,b.x,e.x) + h * vec3f(a.y,b.y,e.y));
}

fn grain(p: vec3f) -> f32 {
    let q = fract(p * 0.1031);
    let r = q + dot(q, q.zyx + 31.32);
    return fract((r.x + r.y) * r.z);
}

struct WarpVertex {
    @builtin(position) position: vec4f,
    @location(0) center: vec2f,
    @location(1) displaced: vec2f,
}

@vertex
fn warp_grid(@builtin(vertex_index) vertex: u32) -> WarpVertex {
    let uv = vec2f(f32(vertex % 65u), f32(vertex / 65u)) / 64.0;
    let t = params.z * 0.05;
    let center = uv - 0.5;
    let weight = 1.0 - smoothstep(0.0, 0.7, length(center));
    let broad = vec2f(simplex(uv * 0.35 + vec2f(t, t * 0.7)),
                      simplex(uv * 0.35 + vec2f(-t * 0.8, t * 0.5) + 50.0));
    let fine = vec2f(simplex(uv * 0.9 + vec2f(t * 1.2 + 100.0, -t)),
                     simplex(uv * 0.9 + vec2f(-t, t * 1.1 + 100.0)));
    return WarpVertex(vec4f(center * 2.0, 0, 1), center, uv + mix(broad, fine, 0.35) * weight);
}

@fragment
fn warp(v: WarpVertex) -> @location(0) vec4f {
    var color = sample_art(v.displaced);
    color *= 1.0 - dot(v.center, v.center) * 0.3;
    let gray = dot(color, vec3f(0.299, 0.587, 0.114));
    color = mix(vec3f(gray), color, 1.25);
    color += vec3f((grain(vec3f(floor(v.position.xy), floor(params.z * 60.0))) - 0.5) * 0.015);
    return vec4f(saturate((color - 0.5) * 1.25 + 0.5) * params.w * 0.75, 1);
}
