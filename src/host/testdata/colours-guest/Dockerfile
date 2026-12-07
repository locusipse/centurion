FROM docker.io/library/node:24-bookworm-slim@sha256:f3690d9da7fcdea20facb2f14f08cbd0f6e442164d8b4bae44f11e850597b48f
RUN npm install --global --registry=https://registry.npmjs.org --no-audit --no-fund \
    @openai/codex@0.174.0 @anthropic-ai/claude-code@2.1.337 \
    && npm cache clean --force
USER node
