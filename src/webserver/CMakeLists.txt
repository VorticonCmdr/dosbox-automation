target_sources(dosboxcommon PRIVATE
  backtrace.cpp
  batch.cpp
  bridge.cpp
  capabilities.cpp
  capture.cpp
  control.cpp
  cpu.cpp
  debug.cpp
  debug_call.cpp
  debug_events.cpp
  disassemble.cpp
  dos.cpp
  dos_io_trace.cpp
  drive.cpp
  freeze.cpp
  input.cpp
  instance_files.cpp
  frame_tap.cpp
  guest_memory.cpp
  io_port.cpp
  memory.cpp
  memory_snapshot.cpp
  video.cpp
  wait.cpp
  webserver.cpp)

# find_package instead of pkg-config: works with both system libjpeg
# (Linux) and vcpkg's libjpeg-turbo (Windows, no pkg-config there)
find_package(JPEG REQUIRED)

target_link_libraries(dosboxcommon PRIVATE
  simde
  base64
  httplib
  json
  JPEG::JPEG
  PNG::PNG)
