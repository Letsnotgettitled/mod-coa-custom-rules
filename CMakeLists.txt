cmake_minimum_required(VERSION 3.20)
project(coa-custom-rules LANGUAGES CXX)

if(DEFINED COA_SDK_DIR AND EXISTS "${COA_SDK_DIR}/cmake/CoAPluginSDKConfig.cmake")
    include("${COA_SDK_DIR}/cmake/CoAPluginSDKConfig.cmake")
endif()

if(TARGET CoA::PluginSDK)
    coa_add_plugin(coa-custom-rules coa_custom_rules.cpp)
else()
    AC_ADD_SCRIPT("${CMAKE_CURRENT_LIST_DIR}/coa_custom_rules.cpp")
endif()