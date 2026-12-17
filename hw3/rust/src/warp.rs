//! warp.rs: your warps (the "Warps" handout; workflow step 6). Write each
//! function as the handout derives it, keeping its name and signature: the
//! given warptest.rs calls them. Directions are in a local frame about +z.
//! A constant density takes no point; the others take the direction's
//! cosine (and the lobe its exponent). The caller checks the support.
//! Until you write a warp, it stops the program when called.

use crate::sampler::Sample2;
use crate::transform::Vec3;

/// A point in the unit disk, (x, y, 0), by Shirley and Chiu's concentric
/// map. Density 1 / pi over the disk's area.
pub fn sample_concentric_disk(u: Sample2) -> Vec3 {
    let _ = (u.u, u.v);
    todo!("sample_concentric_disk: the concentric map (the handout gives the code)")
}
pub fn concentric_disk_pdf() -> f32 {
    todo!("concentric_disk_pdf")
}

/// A direction in the hemisphere about +z with density cos(theta) / pi,
/// by Malley's method.
pub fn sample_cosine_hemisphere(u: Sample2) -> Vec3 {
    let _ = (u.u, u.v);
    todo!("sample_cosine_hemisphere")
}
pub fn cosine_hemisphere_pdf(cos_theta: f32) -> f32 {
    let _ = cos_theta;
    todo!("cosine_hemisphere_pdf")
}

/// A direction uniform on the unit sphere. Density 1 / (4 pi).
pub fn sample_uniform_sphere(u: Sample2) -> Vec3 {
    let _ = (u.u, u.v);
    todo!("sample_uniform_sphere")
}
pub fn uniform_sphere_pdf() -> f32 {
    todo!("uniform_sphere_pdf")
}

/// A direction uniform in the cone about +z whose half-angle has cosine
/// cos_theta_max (in [-1, 1)): the sphere light's sampler.
pub fn sample_uniform_cone(u: Sample2, cos_theta_max: f32) -> Vec3 {
    let _ = (u.u, u.v, cos_theta_max);
    todo!("sample_uniform_cone")
}
pub fn uniform_cone_pdf(cos_theta_max: f32) -> f32 {
    let _ = cos_theta_max;
    todo!("uniform_cone_pdf")
}

/// Barycentric coordinates (b0, b1, b2) uniform over a triangle. Density 2
/// over the (b0, b1) plane.
pub fn sample_uniform_triangle(u: Sample2) -> Vec3 {
    let _ = (u.u, u.v);
    todo!("sample_uniform_triangle")
}
pub fn uniform_triangle_pdf() -> f32 {
    todo!("uniform_triangle_pdf")
}

/// A direction about +z from the normalized Phong lobe of exponent n.
pub fn sample_phong_lobe(u: Sample2, n: f32) -> Vec3 {
    let _ = (u.u, u.v, n);
    todo!("sample_phong_lobe")
}
pub fn phong_lobe_pdf(cos_theta: f32, n: f32) -> f32 {
    let _ = (cos_theta, n);
    todo!("phong_lobe_pdf")
}
