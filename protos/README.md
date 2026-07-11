# Protocol Buffers

Canonical Protocol Buffer contracts for Centurion's embedded, local, and remote
APIs live here.

## Layout

```text
protos/
  centurion/
    v1/
      common.proto
      activity.proto
      workflow.proto
      run.proto
      health.proto
```

The package for the initial API is `centurion.v1`. Generated C++ sources are
build artifacts and do not belong in this source directory unless a later ADR
explicitly changes the generation policy.

## Compatibility rules

- Every enum begins with an `UNSPECIFIED = 0` value.
- Removed field numbers, field names, enum values, and enum names are reserved.
- Existing field meanings do not change within a versioned package.
- Breaking changes use a new versioned package.
- Mutating requests carry a client-generated idempotency key.
- Stream ordering is defined by durable event sequence, not delivery timing.

The first implementation slices include the common run, workflow, activity
event, and health contracts required by the durable-kernel walking skeleton.

## Validation

Format, lint, and compile the complete module descriptor with Buf:

```sh
buf format -w
buf lint
buf build
```

CI should also run `buf breaking` against the repository's main branch once the
initial contract is committed.
