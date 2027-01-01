#!/usr/bin/env python3
"""owned-explain-gen.py -- write src/compiler/diag_osig.inc, the table behind
TUR-E0724's help lines and `tur explain TUR-E0724 <topic>`.

REASONS has one row per message `refuse()` prints in
src/compiler/elab_ownsig.c: the message, its topic, and the one line that
says what to change.  TOPICS has the prose of each topic.  The refused
program and the accepted rewrite of a topic are read from
tools/spike/explain/<topic>.{refused,accepted}.tur, which
tools/spike/owned-explain.sh compiles and runs, so the entry cannot show a
rewrite that is not accepted.

    python3 tools/spike/owned-explain-gen.py           # write the table
    python3 tools/spike/owned-explain-gen.py --check   # fail if it is stale

tests/check-osig-reasons.py (Docs lint) runs --check, and fails when a
message in elab_ownsig.c has no row here or a row has no message there.
"""
import os, sys, textwrap
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
EX = ROOT + '/tools/spike/explain'

def ex(name):
    lines = open('%s/%s.tur' % (EX, name)).read().rstrip('\n').split('\n')
    assert lines[0].startswith(';; ')
    return lines[1:]

# topic -> (title, intro paragraphs, refused note, accepted note, closing)
TOPICS = [
 ('moved', 'a value is used after it moved',
  ["A container, a lambda that captures, or a struct or sum that holds one",
   "has one owner.  Storing it in another container or a global, pushing",
   "it, returning it, or passing it to a `^own` parameter moves it: the",
   "new holder frees it, and the old name is finished."],
  "Refused: `v` is read after `vec-push!` moved it into `rows`.",
  "Accepted: read what is needed before the move.",
  ["The same holds for a field moved out of a struct (the struct cannot be",
   "used whole afterwards) and for a local moved inside a loop: the second",
   "turn would use it after the first moved it, so make the value inside",
   "the loop."]),
 ('view', 'a view is used after its owner changed',
  ["Reading a field, an element or a parameter gives a view: a second name",
   "for memory another name owns.  A view is good until its owner is moved,",
   "assigned, or has the part taken out or overwritten."],
  "Refused: `t` views a field of `b`, and `eat` takes `b` and frees it.",
  "Accepted: read through the view first, and keep a plain value.",
  []),
 ('part', 'a part is stored where an owner is needed',
  ["A field, an element, or the value of a global or of a call the checker",
   "cannot read, is not this function's to give away: its owner still",
   "holds it and will free it.  Storing it in another container or",
   "returning it would give one value two owners."],
  "Refused: `(vec-get rows 0)` is still an element of `rows`.",
  "Accepted: take the element out, so `rows` no longer holds it.",
  ["The takes are `vec-pop!`, `mutmap-take!`, and a `match` on an owner",
   "(its binders own the payload when an arm needs them to).  Otherwise",
   "store a new value, or move the whole owner."]),
 ('kept', 'a borrowed parameter is kept',
  ["A parameter is borrowed unless the function is seen to keep it, and a",
   "caller frees what it lends.  A function that stores a parameter it",
   "only borrows would leave the store holding freed memory."],
  "Refused: `save` stores `v`, and `^borrow` says the caller keeps it.",
  "Accepted: `^own` (or no annotation) lets `save` take it; the caller\n"
  "gives it up.",
  ["Without an annotation a named function is checked both ways and takes",
   "the parameter if it has to.  A lambda and a typeclass method are called",
   "through a type, which says nothing about ownership, so their",
   "parameters are always borrowed: store a value the lambda makes."]),
 ('outlives', 'a view outlives the local it views',
  ["A local is freed where its scope ends.  A function, a `let` or a",
   "branch whose value is a part of such a local would hand out freed",
   "memory."],
  "Refused: `ok-val` reads the payload of `r`, and `r` ends with `rows`.",
  "Accepted: a `match` on `r` takes the payload out; `r`'s shell is freed.",
  ["Returning the local itself is always fine: it moves to the caller.  A",
   "lambda's value must be a value it makes: it is called through a type,",
   "so its caller cannot know that the result is a part of something."]),
 ('paths', 'a value is owned on one path and borrowed on another',
  ["The value of an `if` or a `match`, and of a function, has one answer",
   "to `who frees this?`.  If one path gives a new value and another gives",
   "a borrowed one, the reader can neither free it nor leave it."],
  "Refused: one arm returns the caller's `v`, the other a new vector.",
  "Accepted: without `^borrow`, `pick` takes `v`, and both arms are its.",
  ["The other way out is a new value on every path."]),
 ('global', 'a view of a global is held across a change to it',
  ["A `set!` of a global frees what it held, and so does a call that may",
   "do one.  A local that views the global's value, or a function read out",
   "of a global container, is then freed memory."],
  "Refused: `l` views `log`, and `clear-log` replaces `log`.",
  "Accepted: read a plain value first.",
  []),
 ('fn-value', 'a function used as a value does more than its type says',
  ["A function type says nothing about ownership, so a function called",
   "through one must borrow every parameter and return a new value.  A",
   "named function that keeps a parameter, or returns a view of one, can",
   "be called by name but not stored or passed as a value."],
  "Refused: `save` keeps its parameter, and `f` is `save` as a value.",
  "Accepted: call it by name.",
  ["Passing it straight to a parameter that the callee only calls is also",
   "accepted.  Otherwise wrap it in a lambda that hands it a value the",
   "lambda makes."]),
 ('discard', 'elements are discarded of a container other code may hold',
  ["Overwriting or removing an element frees it.  If the element was",
   "handed to code the checker cannot read (inline C, an untyped call),",
   "that code may still hold it."],
  "Refused: `checksum` is inline C and was handed `rows`' first element.",
  "Accepted: `^borrow` on the inline-C parameter is a promise that the\n"
  "body keeps nothing.",
  ["The checker takes the promise as written.  If the body does keep the",
   "pointer, the program is wrong."]),
 ('order', 'a temporary cannot be bound in operand order',
  ["A new value read by a call is bound to a hidden local so that it can",
   "be freed after the call.  The operands before it must then be bound",
   "first, to keep their order, and a function value computed by an `if`",
   "or a `match` cannot be."],
  "Refused: the `if` runs before `(vec-of 1 2)`, and cannot be bound.",
  "Accepted: bind it yourself.",
  []),
 ('tail', "a self tail call hands on a new value",
  ["A function that calls itself in tail position runs as a loop, so",
   "nothing can be freed after the call.  A new argument made from the",
   "parameter it replaces is fine: the compiler makes the argument, frees",
   "the old value, then calls.  For that the function has to own the",
   "parameter, and every other use of the parameter is then a use of an",
   "owned value: handing it to another call of the function moves it."],
  "Refused: the last call hands `env` a new map, so `weigh` owns `env`.\n"
  "`(weigh env 0)` then hands `env` on, and the next call reads it.",
  "Accepted: bind the call's result.  The call is no longer a tail call,\n"
  "so `weigh` only borrows `env`, and the new map is freed after the\n"
  "call.  The recursion then uses the stack.",
  []),
 ('form', 'ownership inside a form the checker does not rewrite',
  ["A few forms are read but not rewritten, so no free can be placed",
   "inside them: among them a `set!` through `&mut`, and a `defer`.  A value",
   "that would have to be moved or freed there is refused."],
  "Refused: the `set!` through `&mut` would have to free the old vector.",
  "Accepted: a `set!` of the `^mut` local itself.",
  ["Otherwise bind the value with a `let` outside the form."]),
]

# topic -> more pairs: (file stem, refused note, accepted note)
MORE = {
 'form': [('form-2',
   "Refused: what `somef` returns is freed once the `match` has its value,\n"
   "a lambda that captures `k`.  In a function that performs an effect,\n"
   "that value cannot be carried past the free.",
   "Accepted: `o` owns it until the function ends.")],
 'moved': [('moved-2',
   "Refused: the field `xs` moved into `rows`, and is read again.",
   "Accepted: read it before it moves."),
  ('moved-3',
   "Refused: the second turn of the loop would push a `v` the first turn\n"
   "moved.",
   "Accepted: each turn makes the value it moves.")],
 'view': [('view-2',
   "Refused: the first argument views an element of `rows`, and the second\n"
   "argument hands `rows` to `drain`, which takes it.",
   "Accepted: read the plain value first."),
  ('view-3',
   "Refused: `r` views an element of `rows`, and `vec-set!` frees the\n"
   "element it overwrites.",
   "Accepted: read the plain value first."),
  ('view-4',
   "Refused: `w` is a second name for the vector `v` owns, and `set!`\n"
   "frees that vector.",
   "Accepted: read the plain value first.")],
 'part': [('part-2',
   "Refused: the element still belongs to the global `cache`.",
   "Accepted: take it out of the global."),
  ('part-3',
   "Refused: the vector `make-rows` returns is freed after the call, and\n"
   "its element with it.",
   "Accepted: bind it, and take the element out.")],
 'paths': [('paths-2',
   "Refused: `w` is `v` on one path, which this scope already owns, and a\n"
   "new vector on the other.",
   "Accepted: a plain value on both paths.")],
 'fn-value': [('fn-value-2',
   "Refused: `first-row` returns a view of its parameter, and `f` is\n"
   "`first-row` as a value.",
   "Accepted: call it by name."),
  ('fn-value-3',
   "Refused: `make-row` is written in C, which the compiler cannot read,\n"
   "and does not say that each call makes a new vector.",
   "Accepted: `^own` before the return type says so.  (A lambda written\n"
   "in C has no place to say it: move the C into a named function.)")],
 'kept': [('kept-2',
   "Refused: the lambda `size` captured `v`, and may still read it after\n"
   "`vec-push!` moved `v` away.",
   "Accepted: read what is needed before the move, and capture nothing.")],
 'outlives': [('outlives-2',
   "Refused: the lambda hands back `v`, which it captured, and its type\n"
   "cannot say that the result is a view.",
   "Accepted: the lambda returns a value of its own."),
  ('outlives-3',
   "Refused: the inner `let` ends, and frees `r`, before `xs` is read.",
   "Accepted: bind `r` in the scope that reads its payload.")],
 'global': [('global-2',
   "Refused: the handler overwrites a slot of `handlers` while it is being\n"
   "called out of `handlers`; had it been its own slot, the overwrite would\n"
   "free the running function.",
   "Accepted: take the function out, call it, and put it back."),
  ('global-3',
   "Refused: `rotate` is handed a view of `log` and assigns `log`.",
   "Accepted: `rotate` reads the global itself, before it assigns it.")],
}

# One pair more for each message that had none (step 8, twenty-sixth part).
# Two messages still have none, and tests/check-osig-reasons.py names them.
for _topic, _stem, _rn, _an in [
 ('moved', 'moved-4',
  "Refused: `rows` moved out of `b` into `all`, and `size` is then handed\n"
  "the whole of `b`.",
  "Accepted: use the whole struct before a field moves out of it."),
 ('moved', 'moved-5',
  "Refused: `go` captured `v`, and is called after `eat` took `v`.",
  "Accepted: call it before the move."),
 ('moved', 'moved-6',
  "Refused: `eat` took `v`, and the loop assigns `v`, which frees the old\n"
  "value: on the first turn, one that is gone.",
  "Accepted: give `v` a value again before the loop."),
 ('view', 'view-5',
  "Refused: `o` views the field `args`, and the first `match` moved the\n"
  "vector out of that field.",
  "Accepted: use the view before the move."),
 ('view', 'view-6',
  "Refused: `v` is handed to `both`, which takes it, and the second\n"
  "argument assigns `v`.",
  "Accepted: assign it after the call."),
 ('view', 'view-7',
  "Refused: the first argument views the field `xs`, and the second hands\n"
  "the same field to `sum-into`, which takes it.",
  "Accepted: read the plain value first."),
 ('view', 'view-8',
  "Refused: the `if` yields `v` on one path, and the other path moved `v`.",
  "Accepted: each path yields a plain value."),
 ('view', 'view-9',
  "Refused: `w` is a view of the field `xs`, and `set!` would make it the\n"
  "owner of a new vector.",
  "Accepted: a local of its own for the new vector."),
 ('part', 'part-4',
  "Refused: `make-row` is written in C, which the compiler cannot read,\n"
  "so nobody is known to own `r`, and `rows` needs an owner's value.",
  "Accepted: `^own` before the return type says each call makes a new\n"
  "vector."),
 ('part', 'part-5',
  "Refused: the store would leave one vector in two fields of `bag`.",
  "Accepted: assign the global whole; its own parts may move into the new\n"
  "value."),
 ('part', 'part-6',
  "Refused: `items` is on its way out of `bag` while `names-len` reads\n"
  "`bag`.",
  "Accepted: make the call first."),
 ('outlives', 'outlives-4',
  "Refused: each branch makes a `Box` and yields a view of its field; the\n"
  "`Box` is freed when the branch ends.",
  "Accepted: the `if` yields the `Box`, and `b` owns it."),
 ('outlives', 'outlives-5',
  "Refused: `a` is a part of what `make-two` returned, which is freed\n"
  "once the `match` has its value.",
  "Accepted: `t` owns it until the function ends."),
 ('global', 'global-4',
  "Refused: `use` is handed a view of an element of `rows`, and\n"
  "overwrites an element of `rows`, which frees it.",
  "Accepted: read the plain value first."),
 ('global', 'global-5',
  "Refused: the lambda is called out of `fns` and overwrites a slot of\n"
  "`fns`: its own, here, so it would free itself while it runs.",
  "Accepted: a lambda that leaves the vector alone."),
 ('global', 'global-6',
  "Refused: `r` views an element of `rows`, and `grow` overwrites one.",
  "Accepted: read the plain value before the call."),
 ('global', 'global-7',
  "Refused: the lambda in `shown` holds a view of `rows`. The assignment\n"
  "hands the old `rows` to `keep-long`, which frees it when it is short.",
  "Accepted: the lambda holds the length, a plain value, so nothing\n"
  "else holds `rows` when the assignment takes it."),
 ('fn-value', 'fn-value-5',
  "Refused: `c-len` is written in C, which the compiler cannot read, so it\n"
  "may keep `v`; then `len-of` may, and `k` is `len-of` as a value.",
  "Accepted: `^borrow` says the C code keeps nothing."),
 ('discard', 'discard-2',
  "Refused: `checksum` is written in C and may keep the element, so\n"
  "nothing is known to own `rows`, and `overwrite!` discards from it.",
  "Accepted: `^borrow` says the C code keeps nothing."),
 ('discard', 'discard-3',
  "Refused: `first-after-pop` reads an element of `a` and pops `b`. Handed\n"
  "one vector for both, the pop frees the element it is reading.",
  "Accepted: the two parameters are two vectors."),
 ('discard', 'discard-4',
  "Refused: `with-first` holds a read of `v`'s first element while it\n"
  "calls the lambda, and the lambda pops `v`.",
  "Accepted: pop after the call."),
 ('discard', 'discard-5',
  "Refused: `first-len` is lent `rows` and calls `drop-last!`, which pops\n"
  "`rows` by name under the read it holds.",
  "Accepted: call `drop-last!` after `first-len` has returned."),
 ('discard', 'discard-6',
  "Refused: `pop-and-read` reads `rows` by name and pops its parameter.\n"
  "Handed `rows`, it pops the element it is reading.",
  "Accepted: hand it another vector."),
 ('discard', 'discard-7',
  "Refused: `on-tick` holds a lambda that pops `v`, and `first-len` calls\n"
  "`on-tick` while it holds a read of `v`'s first element.",
  "Accepted: the lambda leaves `v` alone."),
 ('order', 'order-2',
  "Refused: the value of `pick` views its second argument, a new vector.\n"
  "That has to be bound before the call -- ahead of the first argument,\n"
  "which the program computes first.",
  "Accepted: bind it with a `let`."),
 ('tail', 'tail-2',
  "Refused: `g` views `v`, so `v` would have to be freed after the tail\n"
  "call, and then the call is no longer a loop.",
  "Accepted: bind the call's result; the call uses the stack."),
 ('form', 'form-3',
  "Refused: `eat` takes `v` inside an `unsafe` form, which the pass does\n"
  "not rewrite.",
  "Accepted: move it outside the form."),
]:
    MORE.setdefault(_topic, []).append((_stem, _rn, _an))

REASONS = [
 # moved
 ("used after it was moved", 'moved', "read what you need from it before the move, or move it last"),
 ("a field is used after it was moved out", 'moved', "read the field before it is moved out"),
 ("used whole after a field was moved out of it", 'moved', "use the struct before a field is moved out of it"),
 ("a loop reads what it captured after it was moved", 'moved', "move it after the loop, or make the value inside the loop"),
 ("a local is moved inside a loop", 'moved', "make the value inside the loop, so that each turn moves its own"),
 ("a moved local is assigned inside a loop", 'moved', "assign it before the loop, or make the value inside the loop"),
 # view
 ("a view is used after its owner was moved", 'view', "read what you need through the view before its owner moves"),
 ("a view is used after its owner was assigned or a part of it was moved", 'view', "read what you need through the view before its owner changes"),
 ("a view is used after a part of its owner was moved out", 'view', "read what you need through the view before the part is moved out"),
 ("a view of a part is used after its container was changed", 'view', "read what you need from the element before the container is changed"),
 ("an operand views a value a later operand moves, assigns or changes", 'view', "bind the earlier operand with a `let` before the call, as a plain value"),
 ("an argument views a local another argument hands over", 'view', "bind what the first argument reads with a `let` before the call"),
 ("an argument assigns a local an earlier argument hands over", 'view', "do the assignment before the call"),
 ("one path moves a local another path's value still views", 'view', "read a plain value on the path that views it, or move it on both"),
 ("an owned value is assigned to a local that views another", 'view', "bind the new value to a name of its own with a `let`"),
 # part
 ("a part of a local is stored where an owner is needed", 'part', "take the part out (`vec-pop!`, `mutmap-take!`, a `match` on the owner), or store a new value"),
 ("a part of a temporary is kept", 'part', "bind the temporary with a `let` and take the part out with a `match`"),
 ("a value nobody here owns is stored where an owner is needed", 'part', "store a value this function made or took with `^own`"),
 ("a value a global (or an unknown call) holds is stored where an owner is needed", 'part', "store a new value: the global or the callee keeps its own"),
 ("a store into one field of a global moves another part of the global out", 'part', "store a new value, or take the part out first"),
 ("a global is taken apart while a call may read or assign a global", 'part', "make the call first and bind its result, then take the global apart"),
 ("a global that was handed to code which may still hold it is taken by its own assignment", 'global', "keep a plain value read from the global in place of a view of it, or assign a value that does not take the old one"),
 # kept
 ("a borrowed parameter is kept", 'kept', "write `^own` on the parameter (or drop `^borrow`); in a lambda, store a value the lambda makes"),
 ("a value a closure or an untyped call may still hold is moved", 'kept', "move it before the closure is made, or do not capture it"),
 # outlives
 ("the function's value views a local that ends with it", 'outlives', "return the local itself, or take the part out with a `match` on it"),
 ("the value of a scope views a local that ends with it", 'outlives', "end the scope with the local itself, or take the part out with a `match` on it"),
 ("a view of a temporary leaves a branch", 'outlives', "bind the temporary with a `let` outside the branch"),
 ("the value of a `match` views its temporary scrutinee", 'outlives', "bind the scrutinee with a `let` first"),
 ("a lambda's value must be owned (it hands back a view)", 'outlives', "have the lambda return a value it makes, not a part of an argument or of what it captured"),
 # paths
 ("a value is owned on one path and borrowed on another", 'paths', "give a new value on every path, or the borrowed one on every path"),
 ("the function's value is owned on one path and a view on another", 'paths', "return a new value on every path, or take the parameter (`^own`, or no `^borrow`)"),
 # global
 ("a view of a global is used after a global may have been assigned", 'global', "read what you need from the global into a plain value first"),
 ("a view of a global is passed to a function that may assign a global", 'global', "pass a plain value read from it, or let the function read the global itself"),
 ("a view into a global container is passed to a function that may change one", 'global', "pass a plain value read from it, or let the function read the global itself"),
 ("a function is called out of a global container while the call may change one (it could free the function while it runs)", 'global', "take the function out of the container, call it, and put it back"),
 ("a function is called out of a local container a lambda may change", 'global', "take the function out of the container, call it, and put it back"),
 ("a view of a part is kept of a local a lambda may change", 'global', "read what you need from the part into a plain value first"),
 # fn-value
 ("a function that consumes a parameter is used as a value", 'fn-value', "call it by name, or wrap it in a lambda that hands it a value the lambda makes"),
 ("a function that may keep a parameter is used as a value", 'fn-value', "call it by name, or wrap it in a lambda that hands it a value the lambda makes"),
 ("a function whose value is a view is used as a value", 'fn-value', "call it by name: through a function type its result must be a new value"),
 ("a lambda owns one function value it captured and borrows another: bind the lambda's result outside it, or capture one of them", 'fn-value', "bind the lambda's result outside it, or capture one of the two"),
 ("a function written in C that does not say its value is new is used as a value", 'fn-value', "write `^own` before its return type if each call makes a new value; if it hands back one it holds, call it by name"),
 ("a lambda written in C returns a value that has an owner", 'fn-value', "move the C into a named function, and write `^own` or `^borrow` before its return type"),
 # discard
 ("a callee or lambda discards elements of a container nobody here owns", 'discard', "discard elements only of a container this function owns or was given"),
 ("a callee or lambda discards elements of a container that was handed to code which may still hold them", 'discard', "do not hand an element to unread code before the container discards it; an inline-C parameter that keeps nothing can say `^borrow`"),
 ("one container is handed for two parameters of a call that discards elements through one of them", 'discard', "hand the call two containers, or read what you need from the element into a plain value before the call"),
 ("a container a lambda may discard elements of is handed to a call that may run that lambda", 'discard', "make the change after the call, or have the lambda work on a container of its own"),
 ("a global container is handed to a call that may discard elements of a global", 'discard', "make the change after the call, or hand the call a container that is not a global"),
 ("a global container is handed to a function that discards elements through that parameter and reads a global by name", 'discard', "hand it a container that is not a global, or let the function use the global by name throughout"),
 ("a callee or lambda discards elements of a global that was handed to code which may still hold them", 'discard', "do not hand an element to unread code before the global discards it; an inline-C parameter that keeps nothing can say `^borrow`"),
 # order
 ("a fresh value is read where the order of the operands before it cannot be kept: bind it with a let", 'order', "bind the new value with a `let` before the call"),
 ("a function value is computed before a fresh value the same call reads: bind one of them with a let", 'order', "bind the function value, or the new value, with a `let` before the call"),
 # tail
 ("a local a self tail call still views would have to be freed after the call (the loop would grow the stack): move it in", 'tail', "bind the new argument with a `let` before the tail call, or bind the call's result and return that (the call then uses the stack)"),
 ("a parameter a self tail call replaces with a new value is used after it was handed on", 'tail', "bind the tail call's result with a `let` and return that (the call then uses the stack), so the function only borrows the parameter"),
 # form
 ("an owner is moved inside a form this spike does not rewrite", 'form', "bind the value with a `let` outside the form"),
 ("ownership cannot be placed inside a form this spike does not rewrite", 'form', "bind the value with a `let` outside the form; assign a `^mut` local with a plain `set!`, not through `&mut`"),
 ("a function value is the value of a scope that has something to free, in a function that performs an effect", 'form', "bind what that scope frees with a `let` of its own, around the code that calls the function"),
]

def cstr(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '\\n"'

def main():
    names = [t[0] for t in TOPICS]
    for why, topic, help_ in REASONS:
        assert topic in names, topic
    out = []
    out.append("/* GENERATED by tools/spike/owned-explain-gen.py from tools/spike/explain/.")
    out.append(" * Do not edit: change the generator or the examples and run it again. */")
    out.append("static const OsigReason osig_reasons_[] = {")
    for why, topic, help_ in REASONS:
        out.append('    { "%s",\n      "%s", "%s" },' % (why.replace('"', '\\"'), topic, help_.replace('"', '\\"')))
    out.append("};")
    out.append("static const OsigTopic osig_topics_[] = {")
    for name, title, intro, rnote, anote, closing in TOPICS:
        body = []
        body.append("TUR-E0724 %s: %s" % (name, title))
        body.append("")
        body += intro
        body.append("")
        body += rnote.split('\n')
        body.append("")
        body += ["    " + l for l in ex(name + '.refused')]
        body.append("")
        body += anote.split('\n')
        body.append("")
        body += ["    " + l for l in ex(name + '.accepted')]
        for stem, rn, an in MORE.get(name, []):
            body.append("")
            body += rn.split('\n')
            body.append("")
            body += ["    " + l for l in ex(stem + '.refused')]
            body.append("")
            body += an.split('\n')
            body.append("")
            body += ["    " + l for l in ex(stem + '.accepted')]
        if closing:
            body.append("")
            body += closing
        body.append("")
        body.append("The messages of this topic, each with what to change:")
        body.append("")
        for why, topic, help_ in REASONS:
            if topic == name:
                body += textwrap.wrap(why, 74, initial_indent="  - ", subsequent_indent="    ")
                body += textwrap.wrap(help_, 74, initial_indent="      ", subsequent_indent="      ")
        for l in body:
            assert len(l) <= 84, l
        # (in parts: C99 promises a string literal of 4095 characters, and
        # the build holds the compiler to that -- -Woverlength-strings)
        out.append('    { "%s", "%s", {' % (name, title))
        size, parts = 0, 1
        for l in body:
            if size + len(l) + 1 > 3000:
                out[-1] += ","
                size, parts = 0, parts + 1
            size += len(l) + 1
            out.append("      " + cstr(l))
        assert parts <= 8, (name, parts)   # OsigTopic.text in diag.c
        out.append("      }")
        out.append("    },")
    out.append("};")
    text = "\n".join(out) + "\n"
    path = ROOT + '/src/compiler/diag_osig.inc'
    if '--check' in sys.argv:
        if not os.path.exists(path) or open(path).read() != text:
            print("owned-explain-gen: src/compiler/diag_osig.inc is stale: run "
                  "python3 tools/spike/owned-explain-gen.py")
            sys.exit(1)
        return
    open(path, 'w').write(text)
    print(len(REASONS), 'reasons', len(TOPICS), 'topics')

main()
