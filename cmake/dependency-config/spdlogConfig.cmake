if(NOT TARGET spdlog::spdlog)
  message(FATAL_ERROR "PSQGlide must add spdlog before CommonLibSSE")
endif()
