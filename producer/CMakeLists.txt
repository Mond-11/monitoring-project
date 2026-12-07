cmake_minimum_required(VERSION 3.16)
project(producer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(producer main.cpp)
target_link_libraries(producer PRIVATE rabbitmq pthread)