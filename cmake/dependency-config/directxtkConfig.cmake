if(NOT TARGET Microsoft::DirectXTK)
  message(FATAL_ERROR "PSQGlide must add DirectXTK before CommonLibSSE")
endif()
