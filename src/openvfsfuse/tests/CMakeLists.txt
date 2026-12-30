add_executable(strtools_test
        strtools_test.cpp
        ../strtools.cpp
)
add_test(NAME strtools_test COMMAND strtools_test)

# The socket and job handling live in the openvfsfuse executable, so the test
# compiles those sources directly rather than linking a library.
add_executable(socketthreadtest
        socketthreadtest.cpp
        ../socketthread.cpp
        ../sharedmap.cpp
        ../strtools.cpp
)
target_include_directories(socketthreadtest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(socketthreadtest PRIVATE nlohmann_json::nlohmann_json Threads::Threads)
add_test(NAME socketthreadtest COMMAND socketthreadtest)

add_executable(openfilestest
        openfilestest.cpp
        ../openfiles.cpp
)
target_include_directories(openfilestest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(openfilestest PRIVATE Threads::Threads)
add_test(NAME openfilestest COMMAND openfilestest)

add_executable(dehydratortest
        dehydratortest.cpp
        ../dehydrator.cpp
        ../openfiles.cpp
        ../socketthread.cpp
        ../sharedmap.cpp
        ../strtools.cpp
)
target_include_directories(dehydratortest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(dehydratortest PRIVATE openvfs nlohmann_json::nlohmann_json Threads::Threads)
add_test(NAME dehydratortest COMMAND dehydratortest)

add_executable(autodehydrationtest
        autodehydrationtest.cpp
        ../autodehydration.cpp
        ../dehydrator.cpp
        ../openfiles.cpp
        ../socketthread.cpp
        ../sharedmap.cpp
        ../strtools.cpp
)
target_include_directories(autodehydrationtest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(autodehydrationtest PRIVATE openvfs nlohmann_json::nlohmann_json Threads::Threads)
add_test(NAME autodehydrationtest COMMAND autodehydrationtest)
