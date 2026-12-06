set(SOURCES WinSystemAmlogic.cpp
            VideoSyncAML.cpp
            AMLDisplay.cpp)

set(HEADERS WinSystemAmlogic.h
            VideoSyncAML.h
            AMLDisplay.h)

if(TARGET ${APP_NAME_LC}::OpenGLES)
  list(APPEND SOURCES WinSystemAmlogicGLESContext.cpp AmlogicSubtitleLayer.cpp)
  list(APPEND HEADERS WinSystemAmlogicGLESContext.h)
endif()

core_add_library(windowing_Amlogic)

if(TARGET ${APP_NAME_LC}::OpenGLES)
  add_library(hdrsubtitle_metadata MODULE HdrSubtitleMetadata.c)
  target_link_libraries(hdrsubtitle_metadata PRIVATE ffmpeg::libavutil)
  if(TARGET ${APP_NAME_LC}::LibDovi)
    target_compile_definitions(hdrsubtitle_metadata PRIVATE HDR_SUBTITLE_LIBDOVI)
    target_link_libraries(hdrsubtitle_metadata PRIVATE ${APP_NAME_LC}::LibDovi)
  endif()
  set_target_properties(hdrsubtitle_metadata PROPERTIES C_VISIBILITY_PRESET default)
  set(hdrsubtitle_dir ${datarootdir}/${APP_NAME_LC}/system/hdrsubtitles)
  install(TARGETS hdrsubtitle_metadata LIBRARY DESTINATION ${hdrsubtitle_dir})
  install(DIRECTORY ${CMAKE_SOURCE_DIR}/system/hdrsubtitles/ DESTINATION ${hdrsubtitle_dir}
          FILES_MATCHING PATTERN "*.py" PATTERN "*.json" PATTERN "NOTICE.md" PATTERN "*.MIT"
          PATTERN "__pycache__" EXCLUDE)
  install(FILES ${CMAKE_SOURCE_DIR}/LICENSES/GPL-2.0-or-later
          DESTINATION ${hdrsubtitle_dir} RENAME LICENSE.txt)
endif()
