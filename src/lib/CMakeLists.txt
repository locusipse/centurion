# Reusable Centurion libraries, ordered by their target dependencies.
add_subdirectory(async)
add_subdirectory(crypto)
add_subdirectory(protocol)
add_subdirectory(config)
add_subdirectory(identity)
# The protocol client (ADR-0042, task 6471) has no execution dependency: it
# links only protocol/config/crypto/identity, never store/workflow/model/
# activity/extension. It is ordered here, before those execution targets even
# exist as CMake targets, so it structurally cannot reach for one by accident.
add_subdirectory(client)
add_subdirectory(store)
add_subdirectory(notify)
add_subdirectory(http)
add_subdirectory(exec)
add_subdirectory(recorded_launch)
add_subdirectory(command_exec)
add_subdirectory(provider)
add_subdirectory(model)
add_subdirectory(activity)
add_subdirectory(extension)
add_subdirectory(workflow)
add_subdirectory(lua)
# On-demand shared-host coordination (ADR-0049). It links centurion::extension
# for the process attestation ADR-0046 already made public, so it is ordered
# after that target and is host-side by construction.
add_subdirectory(host)
# Runtime composition is shared by the stock daemon and future integration
# hosts. These targets must remain library-owned so the runtime never depends
# on command application targets.
add_subdirectory(daemon_service)
add_subdirectory(workspace_activity)
add_subdirectory(daemon_model)
add_subdirectory(runtime)
