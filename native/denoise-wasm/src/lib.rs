//! A plain C-style interface, so the worklet needs no generated JavaScript glue.
use df::tract::{DfParams, DfTract, RuntimeParams};
use ndarray::{ArrayView2, ArrayViewMut2};

// Nothing here needs real randomness; hash maps only want some value.
fn seed(b: &mut [u8]) -> Result<(), getrandom::Error> {
    b.fill(42);
    Ok(())
}
getrandom::register_custom_getrandom!(seed);

pub struct State {
    df: DfTract,
    input: Vec<f32>,
    output: Vec<f32>,
}

#[no_mangle]
pub extern "C" fn alloc(n: usize) -> *mut u8 {
    let mut v = Vec::<u8>::with_capacity(n);
    let p = v.as_mut_ptr();
    std::mem::forget(v);
    p
}

/// # Safety
/// `model` must come from `alloc(len)`; it is freed here. Returns null if the model cannot be loaded.
#[no_mangle]
pub unsafe extern "C" fn create(model: *mut u8, len: usize, limit_db: f32) -> *mut State {
    let bytes = Vec::from_raw_parts(model, len, len);
    let Ok(params) = DfParams::from_bytes(&bytes) else { return std::ptr::null_mut() };
    let Ok(df) = DfTract::new(params, &RuntimeParams::default_with_ch(1).with_atten_lim(limit_db)) else { return std::ptr::null_mut() };
    let n = df.hop_size;
    Box::into_raw(Box::new(State { df, input: vec![0.0; n], output: vec![0.0; n] }))
}

/// # Safety
/// `s` must come from `create`.
#[no_mangle]
pub unsafe extern "C" fn frame_len(s: *mut State) -> usize {
    (*s).df.hop_size
}
/// # Safety
/// `s` must come from `create`.
#[no_mangle]
pub unsafe extern "C" fn input(s: *mut State) -> *mut f32 {
    (*s).input.as_mut_ptr()
}
/// # Safety
/// `s` must come from `create`.
#[no_mangle]
pub unsafe extern "C" fn output(s: *mut State) -> *const f32 {
    (*s).output.as_ptr()
}
/// # Safety
/// `s` must come from `create`.
#[no_mangle]
pub unsafe extern "C" fn set_limit(s: *mut State, db: f32) {
    (*s).df.set_atten_lim(db)
}
/// Returns the local signal to noise ratio in dB.
/// # Safety
/// `s` must come from `create`.
#[no_mangle]
pub unsafe extern "C" fn process(s: *mut State) -> f32 {
    let s = &mut *s;
    let n = s.input.len();
    let (Ok(i), Ok(o)) = (ArrayView2::from_shape((1, n), &s.input[..]), ArrayViewMut2::from_shape((1, n), &mut s.output[..])) else { return -99.0 };
    s.df.process(i, o).unwrap_or(-99.0)
}
