idf_component_register(
    SRCS "meeting_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES recording_archive_service recording_service storage_service task_config wav_file
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
