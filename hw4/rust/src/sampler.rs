//! sampler.rs: your samplers (the "Samplers" handout; workflow steps 2, 4
//! and 5). The interface at the top is given: keep its names, since the
//! given warptest.rs calls make_sampler. Below it, write each sampler as
//! a type that implements Sampler, built on the given hashing.rs, and
//! make make_sampler return the one a name asks for.

/// Two sample values, each in [0, 1).
#[derive(Clone, Copy, Debug, Default)]
pub struct Sample2 {
    pub u: f32,
    pub v: f32,
}

/// A pixel sample's random numbers, dimension by dimension, in the
/// handout's order. Every value depends only on the pixel, the sample's
/// index, the dimension and the seed, never on the thread.
pub trait Sampler: Send {
    /// Start sample `index` of the pixel at (x, y), in the full frame's
    /// coordinates: from here next_1d and next_2d give that sample's
    /// dimensions in order.
    fn start_pixel_sample(&mut self, x: i32, y: i32, index: i32);
    #[allow(dead_code)] // a renderer may draw no 1D dimension (the time is extra credit)
    fn next_1d(&mut self) -> f32;
    fn next_2d(&mut self) -> Sample2;
}

/// The sampler called `name` ("independent", "stratified", "halton",
/// "sobol") for spp samples per pixel and the given seed. TODO (workflow
/// step 2): until you write it, it stops the program.
pub fn make_sampler(name: &str, spp: i32, seed: u64) -> Box<dyn Sampler> {
    let _ = (name, spp, seed);
    todo!("make_sampler: write your samplers (workflow step 2)")
}
