;; Structs and arrays from compiled code, each a call into the
;; interpreter's own steps. A value that is only an operand on the stack
;; (no local holds it) must live through the next allocation: the frame
;; record says where the function stands, so its stack map keeps the value
;; (run with --stress, a collection at every allocation).
(module $g
  (type $box (struct (field i32)))
  (type $pair (struct (field (ref $box)) (field (ref $box))))
  (type $bytes (array (mut i8)))
  (func (export "pair") (param $n i32) (result i32)
    (local $i i32) (local $sum i32) (local $p (ref null $pair))
    (block $done
      (loop $next
        (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
        (local.set $p (struct.new $pair
          (struct.new $box (i32.add (local.get $i) (i32.const 1)))
          (struct.new $box (i32.add (local.get $i) (i32.const 2)))))
        (local.set $sum (i32.add (local.get $sum)
          (i32.add (struct.get $box 0 (struct.get $pair 0 (local.get $p)))
                   (struct.get $box 0 (struct.get $pair 1 (local.get $p))))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (local.get $sum))
  ;; An array filled and summed, its bounds checked.
  (func (export "bytes") (param $n i32) (result i32)
    (local $a (ref $bytes)) (local $i i32) (local $sum i32)
    (local.set $a (array.new $bytes (i32.const 3) (local.get $n)))
    (array.set $bytes (local.get $a) (i32.const 0) (i32.const 10))
    (block $done
      (loop $next
        (br_if $done (i32.ge_u (local.get $i) (array.len (local.get $a))))
        (local.set $sum (i32.add (local.get $sum) (array.get_u $bytes (local.get $a) (local.get $i))))
        (local.set $i (i32.add (local.get $i) (i32.const 1)))
        (br $next)))
    (local.get $sum))
  (func (export "past") (param $n i32) (result i32)
    (array.get_u $bytes (array.new_default $bytes (local.get $n)) (local.get $n))))

;; sum over i of (i + 1) + (i + 2) = n^2 + 2n: 100 -> 10200.
(assert_return (invoke "pair" (i32.const 100)) (i32.const 10200))
;; 10 + 3 * (n - 1)
(assert_return (invoke "bytes" (i32.const 50)) (i32.const 157))
(assert_trap (invoke "past" (i32.const 4)) "out of bounds array access")
