# An async body that drives a session endpoint hangs when it is spawned through a variable

**Severity: medium (a silent hang, no diagnostic).** Compiled `async` runs a
body inline on the spawning thread, so a session op in it blocks that thread
until the peer arrives. A body that CAPTURES a session endpoint is spawned on
its own OS thread instead (`on_thread`, `tur_async_thread_via`) -- the fix of
[compiled-async-fiber-deadlocks-on-a-session-op](../archive/compiled-async-fiber-deadlocks-on-a-session-op.md).
That decision only looks at a lambda written AT the spawn. The same lambda
bound to a local first, `(let [body (fn [] ...)] (async body))`, or captured
by a lambda that spawns it, runs inline, blocks in `recv`, and the program
hangs. No TUR-W0043 either: the warning's lexical check does not see the body.

Found 2026-11-29 while checking
[async-capturing-body-env-never-freed](async-capturing-body-env-never-freed.md)'s
`captured` shape against a thread-backed body.

## Repro

````turmeric
(load "stdlib/session.tur")
(defn free-future [f : ptr<void>] : nil
  ```c
  tur_future_free((TurFuture *)f);
  ```)
(defn via-local [k : int] : int
  (let [[s r] (make-session (Send int Close))]
    (let [body (fn [] : int (let [[n r2] (recv r)] (close r2) (+ n k)))
          t    (async body)]
      (let [s2 (send s 5)] (close s2))
      (let [v (await t)] (free-future t) v))))
(defn main [] : int
  (println (via-local 37))   ; 42 -- hangs instead
  0)
````

`timeout 10 ./a.out` exits 124. The same body written at the spawn,
`(async (fn [] : int ...))`, prints 42 (`session-async-peer-on-thread`).

## Root cause

`src/compiler/elab_concurrent.c` (the `on_thread` block in `elab_async`):
`cl` is taken from `fn_expr` only when it is an `EX_CLOSURE` or `EX_FN`. For
an `EX_VAR` it stays NULL, so no capture is inspected, `async_on_thread` is
false, and `form_mentions_session_op` on the variable finds nothing to warn
about.

## Fix directions

- **Reach the closure through the variable.** A let-bound lambda's binding
  carries `closure_fn_binding`, whose `source_fn_def->closure` lists the
  captures; inspect those as for a literal (and for a capture of `body`
  inside another lambda, the same binding is what the spawn names).
- **Then own the box on the thread.** A thread-backed body is direct-style:
  it reads its env for as long as it runs, unlike a CPS body, which copies
  what it needs past a suspension into its own frame. Today a let-bound box
  spawned once is handed to the spawn (`spawn_owns_env`, and
  `TurAsyncThreadArg.own_env` drops it), but a box the let drops at its exit
  while a spawn it reaches through another lambda still runs -- the
  `captured` shape of `async-let-bound-body-env-kept`, safe today only
  because such a spawn never takes the thread -- would become a
  use-after-free on a thread. Give such a spawn a copy of the box
  (`closure_env_spawn_copyable`, as the per-spawn copy does) or keep the box.
- **Or warn.** If routing through a variable is not done, TUR-W0043 should
  at least fire when the spawned value is a local closure whose captures
  include an endpoint.
