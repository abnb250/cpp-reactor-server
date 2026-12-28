cmake_minimum_required(VERSION 3.16)
project(cpp-reactor-server LANGUAGES CXX)
find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -g")
if(REACTOR_SAN STREQUAL "asan")
    add_compile_options(-O0 -fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
elseif(REACTOR_SAN STREQUAL "tsan")
    add_compile_options(-O1 -fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
elseif(REACTOR_SAN STREQUAL "none")
    add_compile_options(-O2)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
include_directories(${CMAKE_SOURCE_DIR}/include)

add_library(reactor_net
    src/base/Buffer.cpp
    src/base/ThreadPool.cpp
    
    src/net/Channel.cpp
    src/net/EpollPoller.cpp
    src/net/EventLoop.cpp
    src/net/TimerQueue.cpp

    src/net/Acceptor.cpp
    src/net/TcpConnection.cpp
    src/net/EventLoopThread.cpp
    src/net/EventLoopThreadPool.cpp
    src/net/TcpServer.cpp
    src/net/Protocol.cpp
)

add_executable(reactor_skeleton examples/reactor_skeleton.cpp)
target_link_libraries(reactor_skeleton PRIVATE reactor_net)

add_executable(day5_epoll_test examples/day5_epoll_test.cpp)
target_link_libraries(day5_epoll_test PRIVATE reactor_net)

add_executable(day6_remove_test examples/day6_remove_test.cpp)
target_link_libraries(day6_remove_test PRIVATE reactor_net)

add_executable(day6_channel_test examples/day6_channel_test.cpp)
target_link_libraries(day6_channel_test PRIVATE reactor_net)

add_executable(day7_reactor_acceptor examples/day7_reactor_acceptor.cpp)
target_link_libraries(day7_reactor_acceptor PRIVATE reactor_net)

add_executable(day8_buffer_test examples/day8_buffer_test.cpp)
target_link_libraries(day8_buffer_test PRIVATE reactor_net)

add_executable(day8_lifetime_test examples/day8_lifetime_test.cpp)
target_link_libraries(day8_lifetime_test PRIVATE reactor_net)

add_executable(echo_reactor examples/echo_reactor.cpp)
target_link_libraries(echo_reactor PRIVATE reactor_net)

add_executable(day9_echo_client examples/day9_echo_client.cpp)
target_link_libraries(day9_echo_client PRIVATE reactor_net)

target_link_libraries(reactor_net PUBLIC Threads::Threads)

add_executable(day10_threadpool_test examples/day10_threadpool_test.cpp)
target_link_libraries(day10_threadpool_test PRIVATE reactor_net)

add_executable(day11_loopthread_test examples/day11_loopthread_test.cpp)
target_link_libraries(day11_loopthread_test PRIVATE reactor_net)

add_executable(day11_sub_loops_test examples/day11_sub_loops_test.cpp)
target_link_libraries(day11_sub_loops_test PRIVATE reactor_net)

add_executable(day12_queue_test examples/day12_queue_test.cpp)
target_link_libraries(day12_queue_test PRIVATE reactor_net)

add_executable(day12_echo_server examples/day12_echo_server.cpp)
target_link_libraries(day12_echo_server PRIVATE reactor_net)

add_executable(day13_wakeup_test examples/day13_wakeup_test.cpp)
target_link_libraries(day13_wakeup_test PRIVATE reactor_net)

add_executable(day13_runinloop_test examples/day13_runinloop_test.cpp)
target_link_libraries(day13_runinloop_test PRIVATE reactor_net)

add_executable(day14_echo_server examples/day14_echo_server.cpp)
target_link_libraries(day14_echo_server PRIVATE reactor_net)

add_executable(day14_bench examples/day14_bench.cpp)
target_link_libraries(day14_bench PRIVATE reactor_net)

add_executable(day15_timer_test examples/day15_timer_test.cpp)
target_link_libraries(day15_timer_test PRIVATE reactor_net)

add_executable(day16_heartbeat_server examples/day16_heartbeat_server.cpp)
target_link_libraries(day16_heartbeat_server PRIVATE reactor_net)

add_executable(day16_heartbeat_client examples/day16_heartbeat_client.cpp)
target_link_libraries(day16_heartbeat_client PRIVATE Threads::Threads)

add_executable(day17_protocol_test examples/day17_protocol_test.cpp)
target_link_libraries(day17_protocol_test PRIVATE reactor_net)

add_executable(day17_framing_server examples/day17_framing_server.cpp)
target_link_libraries(day17_framing_server PRIVATE reactor_net)