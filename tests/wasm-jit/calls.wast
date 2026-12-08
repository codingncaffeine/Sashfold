;; Calls, between compiled functions and through the interpreter: fib,
;; a loop calling a helper, recursion deeper than compiled calls may take
;; on the machine stack, and the stack overflow trap.
(module
  (global $count (mut i32) (i32.const 0))
  (func $fib (export "fib") (param $n i32) (result i32)
    (global.set $count (i32.add (global.get $count) (i32.const 1)))
    (if (result i32) (i32.lt_s (local.get $n) (i32.const 2))
      (then (local.get $n))
      (else (i32.add (call $fib (i32.sub (local.get $n) (i32.const 1)))
                     (call $fib (i32.sub (local.get $n) (i32.const 2)))))))
  (func $mix (param $a i32) (param $b i32) (result i32)
    (i32.xor (i32.mul (local.get $a) (i32.const 0x9E3779B1)) (i32.rotl (local.get $b) (i32.const 13))))
  ;; a loop that calls a small helper and divides
  (func (export "hash") (param $n i32) (result i32)
    (local $i i32) (local $h i32)
    (local.set $h (i32.const 1))
    (block $done (loop $l
      (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
      (local.set $h (call $mix (local.get $h) (local.get $i)))
      (local.set $h (i32.add (local.get $h) (i32.rem_u (local.get $h) (i32.const 7919))))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))
    (local.get $h))
  ;; recursion deeper than compiled calls' machine-stack budget, then a
  ;; stack overflow that must trap the same way in both tiers
  (func $deep (export "deep") (param $n i32) (result i32)
    (if (result i32) (i32.eqz (local.get $n))
      (then (i32.const 0))
      (else (i32.add (local.get $n) (call $deep (i32.sub (local.get $n) (i32.const 1)))))))
  (func (export "count") (result i32) (global.get $count))
)
(assert_return (invoke "fib" (i32.const 30)) (i32.const 832040))
(assert_return (invoke "count") (i32.const 2692537))
(assert_return (invoke "hash" (i32.const 3000000)) (i32.const 0x78d9dfd9))
(assert_return (invoke "deep" (i32.const 50000)) (i32.const 1250025000))
(assert_exhaustion (invoke "deep" (i32.const 1000000)) "call stack exhausted")
(assert_return (invoke "deep" (i32.const 10)) (i32.const 55))
