# First-party targets. Libraries come before the domains and commands that use
# them. Module names are centurion.<domain>[.<name>].

add_subdirectory(libs/config)

add_subdirectory(libs/supervisor)

add_subdirectory(libs/capability)

# The host composes the capabilities; no capability imports the host.
centurion_allow_domain_dependency(host capabilities)
# The daemon serves the capabilities it composes, and the store capabilities write Centurion's store.
centurion_allow_domain_dependency(daemon capabilities)
centurion_allow_domain_dependency(capabilities store)

add_subdirectory(capabilities)

add_subdirectory(host)

add_subdirectory(process)

add_subdirectory(store)

add_subdirectory(daemon)

add_subdirectory(cmds/centurion)

add_subdirectory(cmds/centuriond)
