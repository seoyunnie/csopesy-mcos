add_executable(multitasking-os
  main.cpp
  cli.cpp
  cli.hpp
  config.cpp
  config.hpp
  memory.cpp
  memory.hpp
  process.hpp
  scheduler.cpp
  scheduler.hpp
)
target_link_libraries(multitasking-os
  PRIVATE Threads::Threads
)

# Optional to avoid duplicate targets when building from repository root.
if(NOT TARGET copy-config)
  add_custom_target(copy-config ALL
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_SOURCE_DIR}/config.txt" "$<TARGET_FILE_DIR:multitasking-os>/config.txt"
    COMMENT "Copying config"
    VERBATIM
  )

  add_dependencies(multitasking-os copy-config)
endif()
