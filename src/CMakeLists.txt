# First-party targets. Libraries come before the domains and commands that use
# them. Module names are centurion.<domain>[.<name>].

add_subdirectory(libs/config)

add_subdirectory(libs/supervisor)

add_subdirectory(libs/capability)

add_subdirectory(host)

add_subdirectory(process)

add_subdirectory(store)

add_subdirectory(daemon)

add_subdirectory(cmds/centurion)

add_subdirectory(cmds/centuriond)
