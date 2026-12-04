idf_component_register(SRCS "minimp4_impl.c"
                       INCLUDE_DIRS ".")

# 这个单头文件库有 fallthrough 写法，项目开了 -Werror 会直接报错
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-implicit-fallthrough)
