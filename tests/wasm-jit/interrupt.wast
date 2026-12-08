;; A loop that never ends, four compiled calls deep, each turn a compiled
;; call: the machine's interrupt (the runner's --deadline) stops it with a
;; trap, from inside compiled code as from the interpreter.
(module
  (func $leaf (param i32) (result i32) (i32.add (local.get 0) (i32.const 1)))
  (func $spin (param $n i32) (result i32)
    (loop $l
      (local.set $n (call $leaf (local.get $n)))
      (br $l))
    (unreachable))
  (func $nest (export "nest") (param i32) (result i32)
    (if (result i32) (i32.eqz (local.get 0))
      (then (call $spin (i32.const 0)))
      (else (call $nest (i32.sub (local.get 0) (i32.const 1))))))
)
;; the last command: once interrupted, a script's machine stays so
(assert_trap (invoke "nest" (i32.const 3)) "interrupted")
