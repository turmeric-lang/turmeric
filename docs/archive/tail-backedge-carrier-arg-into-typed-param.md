# A self tail call handed an element read did not compile

**Severity: medium (a cc error -- `-Wint-conversion`, an error under GCC 14,
or "invalid initializer" -- for an ordinary loop shape).** Flag-independent,
compiled engines. Found 2026-12-04 probing owned-containers-plan P5's drops
around self tail calls. **RESOLVED 2026-12-04** (see Fix).

```turmeric
(defstruct P1 [x : int])

(defn go1 [k : int prev : (Vec int)] : int
  (if (= k 5)
    (vec-len prev)
    (let [g (vec-new)]
      (vec-push! g (vec-of k k))
      (go1 (+ k 1) (vec-get g 0)))))      ; -Wint-conversion

(defn go2 [k : int p : P1] : int
  (if (= k 5)
    (.x p)
    (let [ps (vec-new)]
      (vec-push! ps (P1 (* k 10)))
      (go2 (+ k 1) (vec-get ps 0)))))     ; invalid initializer
```

```text
warning: initialization of 'tur_adt_Vec__int *' from 'int64_t' makes pointer
from integer without a cast [-Wint-conversion]
    tur_adt_Vec__int * __t212 = __ps_211;
error: invalid initializer
```

## Root cause

A self tail call is lowered to a backedge (`emit_tail_backedge`,
`emit_fns.c`): each argument is evaluated into a temporary declared with the
parameter's C type, then the parameters are reassigned. An element read is
emitted as the carrier word, an `int64_t` temp. The backedge bridged the
straddle one way only -- a pointer temp into an `int64_t` parameter -- so a
carrier word into a container pointer or a by-value struct parameter went
through unconverted.

## Fix

The other direction is bridged too: a carrier word into a pointer parameter
is cast (`(T *)(intptr_t)(w)`), and into a by-value aggregate parameter it
goes through `emit_carrier_bridge` (carrier to concrete), as a direct call's
argument does.

Fixture `tail-backedge-carrier-arg-into-typed-param` (a container, a narrow
struct and a wide struct parameter).
