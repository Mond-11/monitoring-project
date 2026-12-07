cmake_minimum_required(VERSION 3.16)
project(consumer CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE rabbitmq pqxx pq pthread)