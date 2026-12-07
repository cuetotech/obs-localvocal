find_package(Threads REQUIRED)
add_executable(localvocal_nemo_ws_tests websocket.cpp)
target_compile_features(localvocal_nemo_ws_tests PRIVATE cxx_std_17)
target_link_libraries(localvocal_nemo_ws_tests PRIVATE Qt6::Core Qt6::Network Threads::Threads)
set_target_properties(localvocal_nemo_ws_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/nemo-tests")
if(MSVC)
  add_custom_command(TARGET localvocal_nemo_ws_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_RUNTIME_DLLS:localvocal_nemo_ws_tests>
      $<TARGET_FILE_DIR:localvocal_nemo_ws_tests> COMMAND_EXPAND_LISTS)
endif()
