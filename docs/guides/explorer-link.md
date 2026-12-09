# Link a pull-request check to Explorer

After CI submits the workflow to the tenant runtime, pass its returned run ID and the public HTTPS origin of that runtime's Explorer deployment to the composite action. The job summary links to the run. Supply `event-sequence` to open a specific event. The action also returns `markdown` for an existing PR comment and `url` for other integrations.

```yaml
- name: Link workflow evidence
  id: evidence
  uses: locusipse/centurion/.github/actions/explorer-link@main
  with:
    origin: ${{ vars.CENTURION_EXPLORER_ORIGIN }}
    run-id: ${{ steps.submit.outputs.run_id }}
```

The configured deployment must retain the run after the job ends. The reviewer signs in through the deployment gateway when opening the link. Generating the link requires no Explorer credential.

