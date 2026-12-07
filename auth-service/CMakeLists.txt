cmake_minimum_required(VERSION 3.16)
project(auth_service CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(auth_service main.cpp)
target_link_libraries(auth_service PRIVATE sqlite3 crypto pthread)