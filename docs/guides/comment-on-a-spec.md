# Comment on a spec a run waits on

A delivery run that waits at a `spec` gate that takes `revise` takes comments
on the spec's lines. Centurion's store records which gate does: `centurion gate
list` shows the gate's answers, and `revise` is among them. No text of the
summary or the prompt marks one
([ADR-0092](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0092-spec-annotations-and-the-revision-loop.md)).
`centurion gate list ROOT --recorded` gives the same list from the store alone,
with no engine database or daemon, for a root run id. The commands:

```sh
centurion annotate show RUN                       # the latest spec version, numbered
centurion annotate add RUN --lines 12-14 --kind replace --text "Say why" --with "New text"
centurion annotate list RUN                       # drafts, batches sent, answers
centurion annotate history RUN --json             # everything the store holds (centurion.spec.v1)
centurion annotate drop RUN c2                    # remove a draft
centurion annotate send RUN                       # one batch; records and answers the gate revise
centurion spec ready RUN                          # mark the latest version ready; the gate still waits
```

`send` and `spec ready` are `centuriond`'s write operations `centurion.spec.send`
and `centurion.spec.ready`
([ADR-0102](https://github.com/locusipse/products/blob/798410609693612edf66abf0a277c8e0b8b51a49/centurion/adrs/0102-centurion-write-operations.md)):
through the `centuriond` that serves the database, or one the command starts on
demand (`--daemon auto`, the default), and with `--local` (or `--daemon never`)
the same handler in this process, which is refused while a daemon serves. Your actor needs `comment` to send and `ready` to mark
a version ready (`centurion actor list`). Ready is a verdict, not an answer: the
gate keeps waiting for approve or reject, and the version takes no more comments
(`send` is refused `version_ready`).

Drafts stay on this machine (`$CENTURION_ANNOTATIONS`, else
`$HOME/.local/state/centurion/annotations`) until `send`. Spec versions,
batches and answers are read from Centurion's store (`CENTURION_STORE`, else
beside the engine's database), never from the run's history. `show`, `add` and
`history` need only that store, with no daemon. `list` and `send` also read the
run tree and the gates the store records, as `gate` does, and `send` records
its `revise` in the store, as `gate approve` records an approval, then answers the
gate through the daemon or the in-process engine database with the ids only. A batch
names the gate it answers by its row in the store (`gate_run_id` and `gate_key`), not by the
engine's question. A rerun of `send` decides what became of an earlier send from the store's
record of the gate's outcome and asks the engine only whether its question still waits: when the
question is answered and the run has not recorded the outcome yet, the gate is `unsettled`, and
`send` sends nothing, keeps the drafts and exits 0 (run it again once the run has continued, with
`centurion serve` or `--local`). No command needs a particular effect capture. A store written
before this change (a development store with batches that name the engine's question) must be
deleted: the spec migration changed in place and no store was released. The delivery conductor answers each batch
with the `centurion-delivery-revise@1` stage, records the new spec version with the
answers and asks the gate again, up to `max_revisions` times (default 3, input of
`centurion delivery start`); approving commits the last version
([delivery chain reference](../../plugins/centurion/skills/author-workflow/references/delivery-chain.md#comment-on-the-spec)).
