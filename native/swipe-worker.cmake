# Included at the end of the staged upstream CMakeLists.txt by swipe-build.sh.
if(NOT HAVE_EXECUTORCH)
    message(FATAL_ERROR "tabula-futo-swipe needs the pinned host ExecuTorch build")
endif()
add_executable(tabula-futo-swipe "${TABULA_SWIPE_NATIVE}/swipe-worker.cpp")
target_link_libraries(tabula-futo-swipe PRIVATE swipe_decoder)
target_link_executorch(tabula-futo-swipe)
target_include_directories(tabula-futo-swipe PRIVATE
    "${EXECUTORCH_ROOT}/third-party/json/include")
install(TARGETS tabula-futo-swipe RUNTIME DESTINATION bin)
