//! bsdf.rs: your BSDF (HW4 handout), one per shading point from the
//! material the surface shader leaves. The public names are fixed: the
//! given bsdftest.rs, warptest.rs and roughdielectric.rs call them. The
//! fields and everything private are yours. Opaque (transmission 0): one
//! GGX lobe with Schlick's Fresnel, F0 = specular (the reflectance head on
//! under every integrator), over a pigment albedo (1 - metallic) / pi that
//! sees the coat's factor (the given ggx_albedo.rs, as under cook: what the
//! coat lets through to it and back), so that coat and pigment together
//! never return more than 1; metallic only removes the pigment, and the
//! ior is for refraction alone. GGX alpha = roughness^2; below MIRROR_ALPHA
//! the lobe is a mirror (a delta). Transmissive (transmission kt > 0): a
//! mixture of two materials over one smooth interface of index ior,
//! (1 - kt) of a coated pigment and kt of a dielectric: the interface's
//! reflection, a delta with the exact Fresnel term tinted by specular (1 on
//! real glass; a lower value takes a reflection away); its refraction, a
//! delta with 1 - F scaled by (eta_i / eta_t)^2 and tinted by the body
//! color, weighted kt; and the pigment weighted 1 - kt under the
//! interface's own factor. kt = 1 is plain glass, kt = 0 the opaque case.
//! A transmissive material with roughness above 0 (alpha at or above
//! MIRROR_ALPHA) is frosted: its interface is a GGX microfacet dielectric
//! (Walter et al. 2007), given complete in roughdielectric.rs, which the
//! Bsdf hands such a material to whole (RoughDielectric::applies, then its
//! eval, pdf and sample): the lines that hand it over are already here.
//! Directions are world space, pointing away from the surface; f is
//! without the cosine; the local frame is the orthonormal basis about N
//! (z along N), which no model here needs a tangent for.
//! Sidedness: wo and wi on the same side of N but opposite sides of Ng, or
//! the reverse, give nothing. Declare it in `main.rs` beside the other
//! modules (`mod bsdf;`). Until you write the rest, every other material
//! is black and --bsdftest fails it.

use crate::roughdielectric::RoughDielectric;
use crate::rt::RtMaterial;
use crate::sampler::Sample2;
use crate::transform::Vec3;

/// Below this alpha (roughness^2) a lobe is a mirror, a delta (HW4 handout).
pub const MIRROR_ALPHA: f32 = 0.001;

/// One sampled direction. For a delta lobe pdf is the probability of
/// choosing it and f is set so that f |cos(theta_i)| / pdf is the
/// throughput; otherwise both are densities per steradian.
#[derive(Clone, Copy, Debug)]
pub struct BsdfSample {
    pub wi: Vec3,
    pub f: Vec3,
    pub pdf: f32,
    pub delta: bool,
}

/* GGX ----------------------------------------------------------------------- */

/// GGX, isotropic, in a local frame with z along the normal (called by
/// --warptest ggx, --bsdftest and roughdielectric.rs). TODO: D(wm), the
/// distribution of microfacet normals, 0 below the surface. Take
/// sin^2(theta) as x^2 + y^2 rather than 1 - cos^2(theta), here and in
/// ggx_lambda: near the pole, where a smooth lobe lives, 1 - cos^2 cancels
/// to a few significant bits in float.
pub fn ggx_d(wm: Vec3, alpha: f32) -> f32 {
    let _ = (wm, alpha);
    0.0
}

/// TODO: Smith's Lambda(w), from which G1 = 1 / (1 + Lambda(w)) and the
/// height-correlated G2 = 1 / (1 + Lambda(wo) + Lambda(wi)).
pub fn ggx_lambda(w: Vec3, alpha: f32) -> f32 {
    let _ = (w, alpha);
    0.0
}

/// A microfacet normal from the distribution of normals visible from wo
/// (Heitz 2018, "Sampling the GGX Distribution of Visible Normals"), wo in
/// the upper hemisphere; its density is G1(wo) max(wo . wm, 0) D(wm) /
/// wo.z. TODO: stretch wo to the configuration where the distribution is
/// the hemisphere of radius 1, sample the projected area of the visible
/// half-disk, and unstretch.
pub fn sample_ggx_visible_normal(wo: Vec3, alpha: f32, u: Sample2) -> Vec3 {
    let _ = (wo, alpha, u);
    Vec3::new(0.0, 0.0, 1.0)
}

/* Bsdf ---------------------------------------------------------------------- */

pub struct Bsdf {
    /* Yours: add what your models need. What is here is a start: the
     * frame, and what hands frosted glass to the given RoughDielectric. */
    t: Vec3, /* the local frame: your orthonormal basis about N, */
    b: Vec3,
    n: Vec3,  /* z along N, */
    ng: Vec3, /* and the geometric normal */
    rough: Option<RoughDielectric>, /* a transmissive material with roughness above 0: the given RoughDielectric's, whole */
    non_delta: bool,
}

impl Bsdf {
    /// The BSDF at a hit: the material, the shading and geometric normals
    /// (ng facing the incoming ray, n on its side), dpdu (not used: every
    /// model here is isotropic, and the frame is your basis about n), and
    /// whether the ray arrived at the front of the surface (for a
    /// dielectric's sides).
    pub fn new(m: &RtMaterial, n: Vec3, ng: Vec3, dpdu: Vec3, entering: bool) -> Bsdf {
        /* TODO: the local frame. z is N; x and y are t and b of your
         * orthonormal basis about N from HW3. Do not use dPdu (BSDFs
         * handout, the local frame). */
        let _ = dpdu; /* keep this line: dpdu is not used, and the line keeps the compiler from warning about it */
        let t = Vec3::new(0.0, 0.0, 0.0);
        let b = Vec3::new(0.0, 0.0, 0.0);

        /* Roughness frosts a transmissive material's interface: the given
         * RoughDielectric takes it whole, here and at the top of eval, pdf
         * and sample. Keep these lines after your frame. */
        if RoughDielectric::applies(m) {
            let rough = Some(RoughDielectric::new(m, t, b, n, ng, entering));
            return Bsdf { t, b, n, ng, rough, non_delta: true };
        }

        /* TODO: every other material: the opaque one (the pigment, the
         * coat's factor, the lobe or the mirror) and the transmissive one
         * over a smooth interface (the two deltas, and the pigment when
         * transmission is below 1). Set non_delta. */
        Bsdf { t, b, n, ng, rough: None, non_delta: false }
    }

    #[allow(dead_code)] // yours to use
    fn to_local(&self, v: Vec3) -> Vec3 {
        Vec3::new(v.dot(self.t), v.dot(self.b), v.dot(self.n))
    }

    #[allow(dead_code)] // yours to use
    fn to_world(&self, v: Vec3) -> Vec3 {
        self.t * v.x + self.b * v.y + self.n * v.z
    }

    /// The finite part of f (the pigment and the rough lobe); the deltas
    /// are sample()'s alone. TODO: the finite part of f.
    pub fn eval(&self, wo: Vec3, wi: Vec3) -> Vec3 {
        if let Some(rough) = &self.rough {
            return rough.eval(wo, wi);
        }
        let _ = (wo, wi, self.ng);
        Vec3::new(0.0, 0.0, 0.0)
    }

    /// The density per steradian with which sample() draws a finite-density
    /// direction wi (the deltas' probabilities are not in it). TODO: the
    /// density sample() draws a finite-density wi with.
    pub fn pdf(&self, wo: Vec3, wi: Vec3) -> f32 {
        if let Some(rough) = &self.rough {
            return rough.pdf(wo, wi);
        }
        let _ = (wo, wi);
        0.0
    }

    /// u1 picks the lobe, u2 the direction in it. None when no direction
    /// comes out (wo below the surface, a sample below the horizon). TODO:
    /// one direction: u1 picks the lobe, u2 the direction in it.
    pub fn sample(&self, wo: Vec3, u1: f32, u2: Sample2) -> Option<BsdfSample> {
        if let Some(rough) = &self.rough {
            return rough.sample(wo, u1, u2);
        }
        let _ = (wo, u1, u2);
        None
    }

    /// Whether any lobe is not a delta, so that next-event estimation can
    /// reach it (delta BSDFs skip NEE; HW4 handout).
    #[allow(dead_code)] // until your kajiya calls it
    pub fn has_non_delta(&self) -> bool {
        self.non_delta
    }

    /// The deltas' masses for wo, per channel, (reflected, transmitted):
    /// what a mirror or an interface reflects and what an interface
    /// transmits (the transmitted mass as power, without the (eta_i /
    /// eta_t)^2 of its radiance). For --bsdftest, which sums them with the
    /// finite part's albedo. TODO: what a mirror or a smooth interface
    /// reflects and what the interface transmits, for wo.
    pub fn delta_masses(&self, wo: Vec3) -> (Vec3, Vec3) {
        let zero = Vec3::new(0.0, 0.0, 0.0);
        if self.rough.is_some() {
            return (zero, zero); /* a rough interface has no deltas */
        }
        let _ = wo;
        (zero, zero)
    }
}
