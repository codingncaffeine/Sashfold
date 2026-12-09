;; Vector loops: f32x4 and i32x4 arithmetic over memory, lane extraction,
;; shuffles and a vector select, compiled (each instruction a call to the
;; interpreter's own vector steps from the compiled code).
(module $v
  (memory (export "memory") 1)
  ;; fill(n): a[i] = i, b[i] = 2 at f32 index i, for 4n lanes from 0 and 32768.
  (func $fill (export "fill") (param $n i32)
    (local $i i32)
    (block $done
      (loop $next
        (br_if $done (i32.ge_u (local.get $i) (i32.mul (local.get $n) (i32.const 4))))
        (f32.store (i32.shl (local.get $i) (i32.const 2)) (f32.convert_i32_u (local.get $i)))
        (f32.store (i32.add (i32.const 32768) (i32.shl (local.get $i) (i32.const 2))) (f32.const 2))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next))))
  ;; dot(n, rounds): the dot product of the two arrays, `rounds` times over.
  (func (export "dot") (param $n i32) (param $rounds i32) (result f32)
    (local $i i32) (local $r i32) (local $acc v128) (local $p i32)
    (call $fill (local.get $n))
    (block $out
      (loop $round
        (br_if $out (i32.ge_u (local.get $r) (local.get $rounds)))
        (local.set $acc (v128.const f32x4 0 0 0 0))
        (local.set $i (i32.const 0))
        (block $done
          (loop $lanes
            (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
            (local.set $p (i32.shl (local.get $i) (i32.const 4)))
            (local.set $acc (f32x4.add (local.get $acc)
              (f32x4.mul (v128.load (local.get $p)) (v128.load offset=32768 (local.get $p)))))
            (local.set $i (i32.add (local.get $i) (i32.const 1)))
            (br $lanes)))
        (local.set $r (i32.add (local.get $r) (i32.const 1)))
        (br $round)))
    (f32.add
      (f32.add (f32x4.extract_lane 0 (local.get $acc)) (f32x4.extract_lane 1 (local.get $acc)))
      (f32.add (f32x4.extract_lane 2 (local.get $acc)) (f32x4.extract_lane 3 (local.get $acc)))))
  ;; mix(x, flag): integer lanes, a shuffle and a vector select.
  (func (export "mix") (param $x i32) (param $flag i32) (result i32)
    (local $v v128)
    (local.set $v (i32x4.add (i32x4.splat (local.get $x)) (v128.const i32x4 1 2 3 4)))
    (local.set $v (i8x16.shuffle 12 13 14 15 8 9 10 11 4 5 6 7 0 1 2 3 (local.get $v) (local.get $v)))
    (local.set $v (select (local.get $v) (i32x4.mul (local.get $v) (local.get $v)) (local.get $flag)))
    (i32.add (i32x4.extract_lane 0 (local.get $v)) (i32x4.extract_lane 3 (local.get $v))))
  ;; past(at): a vector load past the memory's end traps, from compiled code.
  (func (export "past") (param $at i32) (result v128)
    (v128.load (local.get $at))))

;; 0 + 1 + ... + 4095 lanes, each times 2: 2 * 4095 * 4096 / 2 = 16773120, once.
(assert_return (invoke "dot" (i32.const 1024) (i32.const 1)) (f32.const 16773120))
;; Many rounds: the same sum (the accumulator restarts each round).
(assert_return (invoke "dot" (i32.const 1024) (i32.const 400)) (f32.const 16773120))
;; x = 10: lanes 11 12 13 14 reversed = 14 13 12 11; flag set: 14 + 11.
(assert_return (invoke "mix" (i32.const 10) (i32.const 1)) (i32.const 25))
;; flag clear: squares, 196 + 121.
(assert_return (invoke "mix" (i32.const 10) (i32.const 0)) (i32.const 317))
(assert_trap (invoke "past" (i32.const 65530)) "out of bounds memory access")
(assert_return (invoke "past" (i32.const 0)) (v128.const i32x4 0 0x3f800000 0x40000000 0x40400000))
