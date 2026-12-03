set_property(DIRECTORY PROPERTY EXCLUDE_FROM_ALL TRUE)
add_executable(excluded-with-dir ../main.c)
add_executable(opted-back ../main.c)
set_property(TARGET opted-back PROPERTY EXCLUDE_FROM_ALL 0)
