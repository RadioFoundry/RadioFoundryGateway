// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
//! The C23 math functions newer Rust toolchains call for f64/f32 max and min (IEEE 754-2019 maximumNumber and
//! minimumNumber), which the ESP-IDF libc doesn't have. Exported only on bare-metal targets: a hosted libc has its own.

macro_rules! num_max_min {
    ($t:ty, $max:ident, $min:ident) => {
        /// The larger; a NaN loses to a number; +0 is above -0.
        #[cfg_attr(all(not(test), target_os = "none"), no_mangle)]
        pub extern "C" fn $max(x: $t, y: $t) -> $t {
            if x.is_nan() || y > x || (y == x && x.is_sign_negative()) { y } else { x }
        }

        /// The smaller; a NaN loses to a number; -0 is below +0.
        #[cfg_attr(all(not(test), target_os = "none"), no_mangle)]
        pub extern "C" fn $min(x: $t, y: $t) -> $t {
            if x.is_nan() || y < x || (y == x && y.is_sign_negative()) { y } else { x }
        }
    };
}

num_max_min!(f64, fmaximum_num, fminimum_num);
num_max_min!(f32, fmaximum_numf, fminimum_numf);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn numbers_nan_and_zeros() {
        assert_eq!(fmaximum_num(1.0, 2.0), 2.0);
        assert_eq!(fmaximum_num(2.0, 1.0), 2.0);
        assert_eq!(fminimum_num(1.0, 2.0), 1.0);
        assert_eq!(fminimum_num(2.0, -1.0), -1.0);
        assert_eq!(fmaximum_num(f64::NAN, 3.0), 3.0);
        assert_eq!(fmaximum_num(3.0, f64::NAN), 3.0);
        assert_eq!(fminimum_num(f64::NAN, 3.0), 3.0);
        assert_eq!(fminimum_num(3.0, f64::NAN), 3.0);
        assert!(fmaximum_num(f64::NAN, f64::NAN).is_nan());
        assert!(fmaximum_num(-0.0, 0.0).is_sign_positive());
        assert!(fmaximum_num(0.0, -0.0).is_sign_positive());
        assert!(fminimum_num(-0.0, 0.0).is_sign_negative());
        assert!(fminimum_num(0.0, -0.0).is_sign_negative());
        assert_eq!(fmaximum_num(f64::NEG_INFINITY, -1e300), -1e300);
        assert_eq!(fmaximum_numf(f32::NAN, -2.5), -2.5);
        assert_eq!(fminimum_numf(4.0, 1.5), 1.5);
        assert!(fminimum_numf(0.0, -0.0).is_sign_negative());
    }
}
