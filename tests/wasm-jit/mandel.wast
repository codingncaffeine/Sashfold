;; The Mandelbrot set: float loops, conversions and byte stores.
(module $m
  (memory (export "memory") 64)
  ;; render(width, height, max_iter, center_x, center_y, scale): RGBA pixels from address 0.
  (func (export "render") (param $w i32) (param $h i32) (param $max i32) (param $cx f64) (param $cy f64) (param $scale f64) (result i32)
    (local $px i32) (local $py i32) (local $i i32) (local $x f64) (local $y f64) (local $x0 f64) (local $y0 f64)
    (local $xt f64) (local $addr i32) (local $t f64) (local $total i32)
    (local.set $py (i32.const 0))
    (block $done_y
      (loop $rows
        (br_if $done_y (i32.ge_s (local.get $py) (local.get $h)))
        (local.set $px (i32.const 0))
        (block $done_x
          (loop $cols
            (br_if $done_x (i32.ge_s (local.get $px) (local.get $w)))
            (local.set $x0 (f64.add (local.get $cx)
              (f64.mul (f64.sub (f64.convert_i32_s (local.get $px)) (f64.mul (f64.convert_i32_s (local.get $w)) (f64.const 0.5))) (local.get $scale))))
            (local.set $y0 (f64.add (local.get $cy)
              (f64.mul (f64.sub (f64.convert_i32_s (local.get $py)) (f64.mul (f64.convert_i32_s (local.get $h)) (f64.const 0.5))) (local.get $scale))))
            (local.set $x (f64.const 0))
            (local.set $y (f64.const 0))
            (local.set $i (i32.const 0))
            (block $escaped
              (loop $iterate
                (br_if $escaped (f64.gt (f64.add (f64.mul (local.get $x) (local.get $x)) (f64.mul (local.get $y) (local.get $y))) (f64.const 4)))
                (br_if $escaped (i32.ge_s (local.get $i) (local.get $max)))
                (local.set $xt (f64.add (f64.sub (f64.mul (local.get $x) (local.get $x)) (f64.mul (local.get $y) (local.get $y))) (local.get $x0)))
                (local.set $y (f64.add (f64.mul (f64.const 2) (f64.mul (local.get $x) (local.get $y))) (local.get $y0)))
                (local.set $x (local.get $xt))
                (local.set $i (i32.add (local.get $i) (i32.const 1)))
                (br $iterate)))
            (local.set $total (i32.add (local.get $total) (local.get $i)))
            (local.set $addr (i32.shl (i32.add (i32.mul (local.get $py) (local.get $w)) (local.get $px)) (i32.const 2)))
            (if (i32.ge_s (local.get $i) (local.get $max))
              (then (i32.store (local.get $addr) (i32.const 0xFF100808)))
              (else
                (local.set $t (f64.div (f64.convert_i32_s (local.get $i)) (f64.convert_i32_s (local.get $max))))
                ;; a blue-to-gold ramp: R, G, B, A little-endian
                (i32.store8 (local.get $addr) (i32.trunc_f64_s (f64.mul (f64.const 255) (f64.sqrt (local.get $t)))))
                (i32.store8 offset=1 (local.get $addr) (i32.trunc_f64_s (f64.mul (f64.const 200) (local.get $t))))
                (i32.store8 offset=2 (local.get $addr) (i32.trunc_f64_s (f64.sub (f64.const 160) (f64.mul (f64.const 140) (local.get $t)))))
                (i32.store8 offset=3 (local.get $addr) (i32.const 255))))
            (local.set $px (i32.add (local.get $px) (i32.const 1)))
            (br $cols)))
        (local.set $py (i32.add (local.get $py) (i32.const 1)))
        (br $rows)))
    (local.get $total))
)
(assert_return (invoke "render" (i32.const 640) (i32.const 400) (i32.const 200) (f64.const -0.6) (f64.const 0) (f64.const 0.005)) (i32.const 13444357))
