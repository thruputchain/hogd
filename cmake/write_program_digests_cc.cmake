# Render protocol/program-digests.json into a C++ table (cmake/program_digests.cc.in).
#
# Invoked from a build-time custom command, so moving the protocol submodule
# regenerates the table without a fresh configure. hogd parses no JSON at
# runtime: the digests are compiled in.
#
# Inputs: DIGESTS_JSON, DIGESTS_TEMPLATE, DIGESTS_OUTPUT.

# string(JSON) needs CMake 3.19.
cmake_minimum_required(VERSION 3.19)

foreach(var DIGESTS_JSON DIGESTS_TEMPLATE DIGESTS_OUTPUT)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "write_program_digests_cc.cmake: ${var} is not set")
  endif()
endforeach()

if(NOT EXISTS "${DIGESTS_JSON}")
  message(FATAL_ERROR
    "${DIGESTS_JSON} not found: the protocol submodule predates "
    "program-digests.json, which hogd needs to serve *_intro_shapes")
endif()

file(READ "${DIGESTS_JSON}" digests_json)

string(JSON digests_format GET "${digests_json}" format)
if(NOT digests_format STREQUAL "thruput-program-digests-v1")
  message(FATAL_ERROR
    "${DIGESTS_JSON}: unsupported format '${digests_format}', "
    "expected 'thruput-program-digests-v1'")
endif()

string(JSON procedure_count LENGTH "${digests_json}" procedures)
if(procedure_count EQUAL 0)
  message(FATAL_ERROR "${DIGESTS_JSON}: no procedures")
endif()

set(PROGRAM_DIGEST_ENTRIES "")
set(seen_keys "")
math(EXPR last_index "${procedure_count} - 1")
foreach(i RANGE ${last_index})
  string(JSON program GET "${digests_json}" procedures ${i} program)
  string(JSON version GET "${digests_json}" procedures ${i} version)
  string(JSON procedure GET "${digests_json}" procedures ${i} procedure)
  string(JSON program_name GET "${digests_json}" procedures ${i} programName)
  string(JSON name GET "${digests_json}" procedures ${i} name)
  string(JSON digest GET "${digests_json}" procedures ${i} digest)

  foreach(number program version procedure)
    if(NOT "${${number}}" MATCHES "^[0-9]+$")
      message(FATAL_ERROR
        "${DIGESTS_JSON}: procedures[${i}].${number} '${${number}}' "
        "is not an unsigned integer")
    endif()
  endforeach()

  if(NOT digest MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR
      "${DIGESTS_JSON}: procedures[${i}] (${name}) digest is not lowercase hex")
  endif()
  string(LENGTH "${digest}" digest_length)
  if(NOT digest_length EQUAL 64)
    message(FATAL_ERROR
      "${DIGESTS_JSON}: procedures[${i}] (${name}) digest has "
      "${digest_length} hex characters, expected 64")
  endif()

  # A repeated (program, version, procedure) would make lookups ambiguous.
  set(key "${program}/${version}/${procedure}")
  if(key IN_LIST seen_keys)
    message(FATAL_ERROR "${DIGESTS_JSON}: duplicate procedure ${key}")
  endif()
  list(APPEND seen_keys "${key}")

  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," digest_bytes "${digest}")
  string(REGEX REPLACE ",$" "" digest_bytes "${digest_bytes}")
  string(APPEND PROGRAM_DIGEST_ENTRIES
    "    // ${program_name}.${name}\n"
    "    {${program}U, ${version}U, ${procedure}U, {${digest_bytes}}},\n")
endforeach()
set(PROGRAM_DIGEST_COUNT ${procedure_count})

file(READ "${DIGESTS_TEMPLATE}" digests_template)
string(CONFIGURE "${digests_template}" digests_content @ONLY)

get_filename_component(digests_output_dir "${DIGESTS_OUTPUT}" DIRECTORY)
file(MAKE_DIRECTORY "${digests_output_dir}")

# Preserve the timestamp when nothing changed so dependents do not recompile.
set(write_output TRUE)
if(EXISTS "${DIGESTS_OUTPUT}")
  file(READ "${DIGESTS_OUTPUT}" existing_content)
  if(existing_content STREQUAL digests_content)
    set(write_output FALSE)
  endif()
endif()
if(write_output)
  file(WRITE "${DIGESTS_OUTPUT}" "${digests_content}")
endif()
