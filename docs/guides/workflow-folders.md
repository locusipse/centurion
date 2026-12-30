# Workflow folders

Centurion can take workflows from folders that other programs or people keep,
and start one by a name with a prefix, such as `acme/extract`.

## List a folder

Each folder is a table of its own in `config.toml` in Centurion's home
(`$CENTURION_HOME`, else `~/.centurion`):

```toml
[workflow_folder."acme"]
path = "/opt/acme/workflows"
```

- The quoted label only names the entry. An installer appends its own table at
  the end of the file, keeps it by that header, and never edits another's.
- `path` is absolute, or relative to the home and inside it. `~` is not
  expanded.
- With no `workflow_folder` table, nothing changes.

A table without `path`, a `path` that is not a string, is empty or leaves the
home, and `workflow_folder` written any other way are errors that name the key.
Only commands that read the folders report them.

A workflow of a listed folder is still asked about the
[folders and programs](grants.md) its `needs` name.

## What a folder holds

```text
workflows/
  workflows.json        {"schema_version":1,"prefix":"acme"}
  extract/bundle.json   "name": "extract"
  extract/main.lua
```

Each directory with a `bundle.json` is one workflow, an ordinary bundle.
Directories that begin with `.` are skipped. The workflow's name is
`<prefix>/<name in bundle.json>`.

The folder declares the prefix, so moving or copying it does not rename its
workflows. A prefix is a lower-case letter, then up to 31 of `a-z`, `0-9` and
`-`. A name is a lower-case letter or digit, then up to 63 of `a-z`, `0-9`,
`.`, `_` and `-`. A workflow directory or manifest whose real path is outside
its folder is refused.

## Problems

Problems are reported and hide nothing else:

- A folder that does not exist, cannot be read or has no valid
  `workflows.json` contributes no workflow.
- A folder listed twice, or reached by two paths, is read once.
- A broken `bundle.json` or a missing entry file breaks that workflow only.
- Two workflows with one prefixed name, in one folder or in two, are both
  refused. The message names both files. Two folders may share a prefix when
  their names differ.

## List, install and start

```sh
centurion workflow list            # names, folders and problems; --json for centurion.workflows.v1
centurion workflow install         # every workflow that can run
centurion workflow install acme/extract
centurion workflow rehearse /opt/acme/workflows/extract   # see the manifest guide
centurion workflow check --configured   # what changed tools ask of them; see tool-changes.md
centurion workflow convert /opt/acme/workflows/extract    # an earlier manifest
centurion run start acme/extract --input '{}' --wait
centurion delivery start acme/extract --input '{}'
```

`run start` and `delivery start` take names, as they always did; a command that
takes a file or directory (`bundle install`, `script run`, `eval`) takes only a
path, so a name is never read as a path or a path as a name.

A start by a prefixed name installs that workflow from its folder, and the
other workflows of the same folder so that its child runs resolve by name. A
sibling that cannot be installed is a warning, unless the workflow lists it in
its `children`: then the start is refused with its problem. A workflow that calls one from
another folder needs that one installed first (`workflow install`).

A name that no folder holds, or a `name@version` other than the folder's, is
left to the installed bundles.

A `bundle.json` of the earlier form is listed with the fields it is missing and
the command that converts it, and so is one that still says `TODO`; neither is
installed or started. See [the manifest guide](bundle-manifest.md).

## What a run keeps

Installing freezes the files in the engine's database, as `bundle install`
does. A run, its resume and its replay use what it started with, whatever
happens to the folder later. A file changed under an installed version is
refused at the next start: raise `version` in `bundle.json`.

Folders are read by the command that names them. A child run that a workflow
starts takes the installed bundle, so removing a folder, or adding a duplicate
name, does not remove what is already installed
(`centurion bundle retire NAME@VERSION` does).

## `centurion.workflows.v1`

```json
{"format":"centurion.workflows.v1",
 "folders":[{"entry":"acme","path":"/opt/acme/workflows","prefix":"acme","problems":[]}],
 "workflows":[{"name":"acme/extract","version":1,"path":"/opt/acme/workflows/extract","entry":"acme","problems":[]}]}
```

`prefix`, `name` and `version` are `null` when they could not be read. A
workflow with no `problems` can be started.

## Trust

A listed folder is trusted as your own workflow files are: a workflow gets the
grants its manifest asks for and the runtime's checks allow. Listing parses
JSON and reads files; it runs no Lua.
