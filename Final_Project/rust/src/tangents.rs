//! tangents.rs: the tangents of a triangle, given complete (HW4 handout;
//! Suggested Workflow, step 13); the twin of the C++ kit's tangents.h. A
//! normal map bends the shading normal about the surface's two tangents,
//! dP/du and dP/dv, which a scene's shader reads from the shade context as
//! dPdu and dPdv (rt.rs). You do not write the formula. Call
//! `triangle_tangents` where you fill the context at a triangle's hit, and
//! store its two vectors there. JunkShop's normal maps need them, and the
//! test scene NormalMap checks them.

use crate::transform::Vec3;

/// The tangents of the triangle (p0, p1, p2), its vertices in world space
/// and in the order of its indices, from the texture coordinates of the
/// same three vertices (`None` when the mesh has none). With e1 = p1 - p0,
/// e2 = p2 - p0, (du1, dv1) = st1 - st0 and (du2, dv2) = st2 - st0:
///   dPdu = (dv2 e1 - dv1 e2) / det, dPdv = (du1 e2 - du2 e1) / det,
///   det = du1 dv2 - dv1 du2.
/// They are constant over the triangle, and they are not unit vectors: a
/// shader normalizes them. Without texture coordinates, or when det is 0
/// (a triangle that is a line in the texture), they are two unit vectors
/// perpendicular to the triangle's normal, so that a shader always gets a
/// frame. Returns (dPdu, dPdv).
pub fn triangle_tangents(p0: Vec3, p1: Vec3, p2: Vec3, st: Option<[[f32; 2]; 3]>) -> (Vec3, Vec3) {
    let e1 = p1 - p0;
    let e2 = p2 - p0;
    if let Some([st0, st1, st2]) = st {
        let (du1, dv1) = (st1[0] - st0[0], st1[1] - st0[1]);
        let (du2, dv2) = (st2[0] - st0[0], st2[1] - st0[1]);
        let det = du1 * dv2 - dv1 * du2;
        if det.abs() > 1e-12 {
            return ((e1 * dv2 - e2 * dv1) / det, (e2 * du1 - e1 * du2) / det);
        }
    }
    /* no st to go by: the frame about the triangle's normal */
    let n = e1.cross(e2).normalized();
    let a = if n.x.abs() < 0.9 { Vec3::new(1.0, 0.0, 0.0) } else { Vec3::new(0.0, 1.0, 0.0) };
    let dpdu = a.cross(n).normalized();
    (dpdu, n.cross(dpdu))
}
