# Private run-only broker. No build tools or project configuration are invoked.
cmake_minimum_required(VERSION 3.28)
include("${CMAKE_CURRENT_LIST_DIR}/NativeSupport.cmake")
if(NOT DEFINED LITRITY_RUN_REQUEST OR NOT IS_ABSOLUTE "${LITRITY_RUN_REQUEST}" OR
   NOT EXISTS "${LITRITY_RUN_REQUEST}" OR IS_DIRECTORY "${LITRITY_RUN_REQUEST}")
    message(FATAL_ERROR "Automatic run requires an existing absolute request file")
endif()
file(SIZE "${LITRITY_RUN_REQUEST}" request_size)
if(request_size GREATER 16777216)
    message(FATAL_ERROR "Automatic run request exceeds its byte limit")
endif()
file(READ "${LITRITY_RUN_REQUEST}" request)
string(JSON schema ERROR_VARIABLE schema_error GET "${request}" schema)
if(schema_error OR NOT schema STREQUAL "1")
    message(FATAL_ERROR "Unsupported automatic run request schema")
endif()
foreach(key IN ITEMS application workingDirectory processResult)
    string(JSON value ERROR_VARIABLE value_error GET "${request}" "${key}")
    string(JSON type ERROR_VARIABLE type_error TYPE "${request}" "${key}")
    if(value_error OR type_error OR NOT type STREQUAL "STRING" OR
       NOT IS_ABSOLUTE "${value}" OR "${value}" MATCHES ";")
        message(FATAL_ERROR "Automatic run requires an absolute '${key}' path without semicolons")
    endif()
    set(${key} "${value}")
endforeach()
if(NOT EXISTS "${application}" OR IS_DIRECTORY "${application}" OR NOT IS_DIRECTORY "${workingDirectory}")
    message(FATAL_ERROR "Automatic run executable or working directory is missing")
endif()
if(processResult STREQUAL LITRITY_RUN_REQUEST OR processResult STREQUAL application)
    message(FATAL_ERROR "Automatic run process result must be a distinct file")
endif()
string(HEX "${LITRITY_RUN_REQUEST}" request_hex)
# The only child arguments are fixed ASCII and an ASCII encoding of a path.
# Program arguments stay in UTF-8 JSON, independent of the platform argv codec.
# Omitting OUTPUT/ERROR destinations streams directly without buffering all
# program output. The default stdin is inherited; NONE avoids text conversion.
execute_process(COMMAND "${application}" --litrity-run-request "${request_hex}"
    WORKING_DIRECTORY "${workingDirectory}" RESULT_VARIABLE process_status
    ENCODING NONE COMMAND_ECHO NONE)
litrity_native_json_string(status_json "${process_status}")
file(WRITE "${processResult}" "{\"schema\":1,\"status\":${status_json}}\n")
