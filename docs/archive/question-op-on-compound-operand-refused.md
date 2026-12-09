# question-op-on-compound-operand-refused

Severity: low (a false refusal, with a misleading message; no miscompile).
Found and resolved 2026-12-06.

`?` over a typed `Result` or `Option` worked when the operand was a variable
or a call of a named function, but not when it was an `if`, a `match`, a
`let`, or a call of a local lambda.

## Repro

```turmeric
(defn half [n : int] : (Result int cstr)
  (if (= (mod n 2) 0) (Ok (/ n 2)) (Err "odd")))

(defn pick [n : int] : (Result int cstr)
  (Ok (? (if (> n 10) (half (- n 10)) (half n)))))
```

```text
error [TUR-E0001]: function '__tur-q-is-err?' arg 1: expected ptr<void>, got (Result int cstr)
```

The message names an internal helper the user never wrote.

## Cause

`elab_question` (`src/compiler/elab_forms.c`) picks the typed lowering from
the operand's static type, which it reads without elaborating the operand
(`question_operand_sum`): a variable's binding, or a named callee's declared
result type. Any other operand fell through to the lowering for the old
pointer-carried Result, whose `ptr<void>` helpers refuse a typed sum.

## Resolution

A compound operand the typed path cannot read is bound first,
`(let [__q_N inner] (? __q_N))`. The inner `?` reads the local's type: a typed
`Result` / `Option` takes the `match` lowering, and the old pointer-carried
Result still reaches the helpers. The operand is elaborated once either way.

Fixture: `question-op-on-compound-operand` (an `if`, a `match`, a `let` and a
local lambda's call as the operand, both success and failure paths).
