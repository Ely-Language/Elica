cmake_minimum_required(VERSION 3.50)
project(elica_compiler C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin")

include_directories(include external)

file(GLOB_RECURSE SOURCES "src/*.cpp")


add_executable(elica src/main.cpp ${SOURCES})

option(ELICA_WITH_CLANG "Link the LLVM/Clang C++ frontend (needs matching ucrt64/MSVC ABI)" ON)
if(ELICA_WITH_CLANG)
    find_package(LLVM CONFIG QUIET)
    find_package(Clang CONFIG QUIET)
    if(LLVM_FOUND AND Clang_FOUND)
        message(STATUS "LLVM/Clang ${LLVM_PACKAGE_VERSION}: ${LLVM_DIR}")
        target_include_directories(elica PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
        target_link_libraries(elica PRIVATE clang-cpp LLVM)
        target_compile_definitions(elica PRIVATE ELICA_WITH_CLANG=1)
        find_package(ZLIB QUIET)
        find_package(zstd CONFIG QUIET)
        find_package(LLD CONFIG QUIET)
        if(LLD_FOUND AND TARGET lldMinGW AND TARGET lldELF)
            message(STATUS "LLD linkers: ${LLD_DIR}")
            target_include_directories(elica PRIVATE ${LLD_INCLUDE_DIRS})
            target_link_libraries(elica PRIVATE lldMinGW lldELF)
            target_compile_definitions(elica PRIVATE ELICA_WITH_LLD=1)
        else()
            message(WARNING "LLD not found; linking with LLD will be unavailable")
        endif()
    else()
        message(WARNING "LLVM/Clang not found; building without Clang frontend")
    endif()
endif()

if(WIN32)
    # Host C++ headers/import libraries for the in-process ORC JIT ("elica run").
    get_filename_component(_elica_host_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(_elica_host_root "${_elica_host_bin}/.." ABSOLUTE)
    file(GLOB _elica_host_cxx_dirs "${_elica_host_root}/include/c++/*")
    list(SORT _elica_host_cxx_dirs)
    if(_elica_host_cxx_dirs)
        list(GET _elica_host_cxx_dirs -1 _elica_host_cxx_dir)
        file(GLOB _elica_host_cxx_arch_dirs "${_elica_host_cxx_dir}/*-w64-mingw32")
        list(SORT _elica_host_cxx_arch_dirs)
        if(_elica_host_cxx_arch_dirs)
            list(GET _elica_host_cxx_arch_dirs -1 _elica_host_cxx_arch_dir)
            target_compile_definitions(elica PRIVATE
                ELICA_HOST_CXX_INCLUDE="${_elica_host_cxx_dir}"
                ELICA_HOST_CXX_ARCH_INCLUDE="${_elica_host_cxx_arch_dir}"
                ELICA_HOST_C_INCLUDE="${_elica_host_root}/include"
                ELICA_HOST_LIB_DIR="${_elica_host_root}/lib")
        endif()
    endif()

    # Keep the dev binary self-contained for the ucrt64 toolchain: compiler
    # runtime DLLs and linked Clang/LLVM DLLs are copied next to elica.exe.
    get_filename_component(_elica_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    foreach(_dll IN ITEMS libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll
                           libc++.dll libc++abi.dll libunwind.dll
                           libffi-8.dll libxml2-16.dll libiconv-2.dll
                           zlib1.dll libzstd.dll)
        if(EXISTS "${_elica_compiler_bin}/${_dll}")
            add_custom_command(TARGET elica POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${_elica_compiler_bin}/${_dll}" "$<TARGET_FILE_DIR:elica>")
        endif()
    endforeach()
    if(ELICA_WITH_CLANG AND LLVM_FOUND AND Clang_FOUND)
        foreach(_target IN ITEMS clang-cpp LLVM)
            if(TARGET ${_target})
                add_custom_command(TARGET elica POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "$<TARGET_FILE:${_target}>" "$<TARGET_FILE_DIR:elica>")
            endif()
        endforeach()
    endif()
endif()
