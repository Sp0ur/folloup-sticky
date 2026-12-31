idf_component_register(
    SRCS "transcription_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES background_worker esp_timer gemini_service recording_archive_service
             recording_service storage_service wav_file
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
