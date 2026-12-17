//! warptest.rs: --warptest WARP N [PARAM] (the "Warps" handout, Section
//! 4), given complete: N samples of a warp, one "x y z pdf" line each ("x
//! y 0 pdf" for the disk, "b0 b1 b2 pdf" for the triangle), each pdf
//! computed from its point, for tools/warptest.py's chi-square test and
//! pictures. The 2D samples are the N samples of pixel (0, 0) under
//! --sampler, independent unless given. It calls your sampler and your
//! warps by the names sampler.rs and warp.rs fix; your warp_test in rt.rs
//! calls it.

use std::io::{BufWriter, Write};

use crate::options::Options;
use crate::sampler::make_sampler;
use crate::warp::*;

pub fn run_warp_test(o: &Options) -> i32 {
    let w = o.warp.as_str();
    let param = o.warp_param;
    if w == "ggx" && !(param > 0.0 && param <= 1.0) {
        eprintln!("--warptest ggx: alpha must be in (0, 1], not {}", param);
        return 1;
    }
    if w == "uniform_cone" && !(param >= -1.0 && param < 1.0) {
        eprintln!("--warptest uniform_cone: cosThetaMax must be in [-1, 1), not {}", param);
        return 1;
    }
    if w == "phong" && !(param >= 0.0) {
        eprintln!("--warptest phong: the exponent must be at least 0, not {}", param);
        return 1;
    }
    let name = if o.sampler.is_empty() { "independent" } else { o.sampler.as_str() };
    let mut sampler = make_sampler(name, o.warp_count, o.seed);
    let stdout = std::io::stdout();
    let mut out = BufWriter::with_capacity(1 << 16, stdout.lock());
    for i in 0..o.warp_count {
        sampler.start_pixel_sample(0, 0, i);
        let u = sampler.next_2d();
        let (p, pdf) = match w {
            "disk" => (sample_concentric_disk(u), concentric_disk_pdf()),
            "cosine_hemisphere" => {
                let p = sample_cosine_hemisphere(u);
                (p, cosine_hemisphere_pdf(p.z))
            }
            "uniform_sphere" => (sample_uniform_sphere(u), uniform_sphere_pdf()),
            "uniform_cone" => {
                let p = sample_uniform_cone(u, param);
                let pdf = if p.z >= param { uniform_cone_pdf(param) } else { 0.0 };
                (p, pdf)
            }
            "triangle" => (sample_uniform_triangle(u), uniform_triangle_pdf()),
            "phong" => {
                let p = sample_phong_lobe(u, param);
                (p, phong_lobe_pdf(p.z, param))
            }
            "ggx" => {
                /* GGX's visible normals for wo along the normal, where they
                 * are distributed as D(wm) cos(theta_m). */
                let up = crate::transform::Vec3::new(0.0, 0.0, 1.0);
                let p = crate::bsdf::sample_ggx_visible_normal(up, param, u);
                (p, crate::bsdf::ggx_d(p, param) * p.z)
            }
            _ => {
                eprintln!("--warptest: no warp '{}'", w);
                return 1;
            }
        };
        if writeln!(out, "{} {} {} {}", p.x, p.y, p.z, pdf).is_err() {
            return 1;
        }
    }
    if out.flush().is_err() {
        return 1;
    }
    0
}
