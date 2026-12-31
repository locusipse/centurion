# First-party targets. Libraries come before the domains and commands that use
# them. Module names are centurion.<domain>[.<name>].

add_subdirectory(libs/config)

add_subdirectory(libs/supervisor)

add_subdirectory(libs/capability)

add_subdirectory(libs/process_identity)
# Slots of a pool passed on to the commands their holder runs.
add_subdirectory(libs/pool_lease)

add_subdirectory(libs/script_entry)

# The host composes the capabilities; no capability imports the host.
centurion_allow_domain_dependency(host capabilities)
# The daemon serves the capabilities it composes, and the store capabilities write Centurion's store.
centurion_allow_domain_dependency(daemon capabilities)
centurion_allow_domain_dependency(capabilities store)
# The host opens the engine over Centurion's store, and its public interface names the store.
centurion_allow_domain_dependency(host store)
# The daemon's interface and its actions read and write Centurion's store, and serve migrates it before the daemon lock.
centurion_allow_domain_dependency(daemon store)
# The daemon opens the engine with the host's composition of it.
centurion_allow_domain_dependency(daemon host)
# The daemon registers the process capabilities on the runtime it serves.
centurion_allow_domain_dependency(daemon process)

add_subdirectory(capabilities)

add_subdirectory(host)

add_subdirectory(process)

add_subdirectory(store)

add_subdirectory(daemon)

add_subdirectory(cmds/centurion)

add_subdirectory(cmds/centuriond)

# The program every agent call's vendor program is started through.
add_subdirectory(cmds/centurion-call-anchor)
