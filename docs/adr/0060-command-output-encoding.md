# 0060 — Command output is encoded, never rejected

- Status: accepted
- Date: 2026-09-23
- Author: Claude Code agent, Centurion task 5806
- Accepted-by: Claude Code agent, Centurion task 5806
- Accepted-on: 2026-09-23
- Ratification: self

## Context

A command's output is bytes. `result_json` is JSON, and that column carries a
`json_valid` CHECK. Something has to sit between the two, and where it sits
matters: the conversion runs AFTER the command has already executed.

That ordering decides the whole design. A converter that can fail would turn
"the tool printed a stray byte" into "the activity failed", discarding the only
record of work that really happened — and it would fail at the least
recoverable moment, with the effect already in the world and nothing to retry
safely.

## Decision

`centurion.exec:encoding` is TOTAL. Every byte sequence has an encoding, and
anything that could not be carried faithfully is stated rather than hidden.

### Invalid UTF-8 is repaired and MARKED, not rejected

Invalid sequences become U+FFFD and the stream's `encoding_` becomes
`lossy_utf8`. The marker is the point: a reader that cannot distinguish a
faithful transcript from a repaired one has to treat every transcript as
suspect. One replacement per maximal invalid subpart, so a binary blob on
stdout does not expand threefold on its way into the database.

### Overlong forms, surrogates and out-of-range scalars are invalid

Each decodes to a plausible scalar under a naive decoder, and each is a way to
give one character several spellings. Accepting them would make "valid UTF-8" a
weaker claim than it sounds, and would let a value past a filter that had
inspected only the canonical form.

### C0 controls are escaped

A transcript must not be able to drive whatever later renders it. Escape
sequences, bells and carriage-return overwrites are the command's output, not
instructions to a terminal, so every C0 control and U+007F is escaped.

The escape is INERT TEXT, not a JSON `\u` escape. An ESC byte becomes the six
characters `\`, `u`, `0`, `0`, `1`, `b`, and a JSON decoder reading the stored
value returns those six characters — not the control byte. Emitting a real
JSON escape would satisfy `json_valid` while decoding straight back to ESC,
which is the outcome this rule exists to prevent; the control character is
gone for good rather than merely encoded in transit.

Tab, newline and carriage return survive as themselves: they are structure in a
transcript rather than control codes to defend against, and JSON escapes them
on serialization anyway. Escaping is not a repair, so it does NOT mark the
stream lossy — nothing was lost.

### A byte ceiling never splits a character

Truncation backs off to a character boundary. A ceiling that cut mid-sequence
would manufacture invalid UTF-8 the command never wrote, and the stream would
then be marked lossy because of OUR limit rather than its output — the marker
would be reporting our own damage.

This is enforced where the ceiling is applied, in the supervisor's bounded
append, not only in the encoder: the encoder can repair a split sequence, but
repairing damage we caused is not the same as not causing it.

### Truncation and fidelity are separate facts

`truncated_` and `encoding_` are independent. "Cut short" and "could not be
represented faithfully" are different things to know about a transcript, and a
caller may care about either.

## Consequences

- `command.exec` (task 6703) and the provider adapters can put captured output
  into `result_json` without a failure path for malformed output, because there
  is no such path.
- The encoder's output is always valid UTF-8, whatever went in, so it can
  always satisfy the column's `json_valid` CHECK.
- What this does NOT decide: where a transcript is staged when it exceeds what
  belongs inline (task 6588), and redaction of secrets in captured output
  (task 5808). Both operate on the encoded text this produces.
