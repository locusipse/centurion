# Link a pull-request check to Explorer

This guide records how the maintainers link a pull-request check to a run; it
needs a hosted Centurion Explorer deployment, which is not published.
[Centurion Explorer](https://github.com/locusipse/centurion-explorer), a separate run viewer, is public. A hosted
deployment serves Explorer over HTTPS for the Centurion runtime that CI submits
workflows to, and signs reviewers in before it shows a run.

After CI submits the workflow to that runtime, pass the returned run ID and the public HTTPS origin of the Explorer deployment to the composite action. The job summary links to the run. Supply `event-sequence` to open a specific event. The action also returns `markdown` for an existing PR comment and `url` for other integrations.

```yaml
- name: Link workflow evidence
  id: evidence
  uses: locusipse/centurion/.github/actions/explorer-link@main
  with:
    origin: ${{ vars.CENTURION_EXPLORER_ORIGIN }}
    run-id: ${{ steps.submit.outputs.run_id }}
```

The configured deployment must retain the run after the job ends. The reviewer signs in to the deployment when opening the link. Generating the link requires no Explorer credential.

