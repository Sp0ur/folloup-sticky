idf_component_register(
    SRCS "background_worker.cpp"
    INCLUDE_DIRS "include"
    REQUIRES heap task_config
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
