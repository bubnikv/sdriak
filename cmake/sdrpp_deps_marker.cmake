# The marker of a finished dependency build: which recipes, and which root
# packages of them, a deps install prefix holds. Build trees with different
# modules enabled share one prefix, so a prefix with more roots than a tree
# needs is as good as an exact match.
#
# Line 1 is the hash of the recipes and the build settings, line 2 the
# comma-separated roots, or "all".
include_guard(GLOBAL)

# Which of `roots` (comma-separated, empty for all) the prefix lacks: out_var
# gets "" when it has them all. out_installed gets the roots it has, "" when it
# was built from other recipes or settings. single_line_hash covers the roots
# too: it is the only line of a marker in an install prefix cached by CI.
function(sdrpp_read_deps_marker marker recipe_hash single_line_hash roots out_var out_installed)
    set(_wanted "${roots}")
    if ("${_wanted}" STREQUAL "")
        set(_wanted "all")
    endif ()
    string(REPLACE "," ";" _missing "${_wanted}")
    set(_installed "")

    if (EXISTS "${marker}")
        file(STRINGS "${marker}" _lines)
        list(LENGTH _lines _count)
        if (_count EQUAL 1 AND "${_lines}" STREQUAL "${single_line_hash}")
            set(_installed "${_missing}")
        elseif (_count EQUAL 2)
            list(GET _lines 0 _stored_hash)
            if ("${_stored_hash}" STREQUAL "${recipe_hash}")
                list(GET _lines 1 _installed)
                string(REPLACE "," ";" _installed "${_installed}")
            endif ()
        endif ()
    endif ()

    if ("all" IN_LIST _installed)
        set(_missing "")
    elseif (_installed)
        list(REMOVE_ITEM _missing ${_installed})
    endif ()
    set(${out_var} "${_missing}" PARENT_SCOPE)
    set(${out_installed} "${_installed}" PARENT_SCOPE)
endfunction()

# Records that the prefix has `roots` besides those in the list `installed`.
function(sdrpp_write_deps_marker marker recipe_hash roots installed)
    string(REPLACE "," ";" _all "${roots}")
    if ("${roots}" STREQUAL "" OR "all" IN_LIST installed)
        set(_all "all")
    else ()
        list(APPEND _all ${installed})
        list(REMOVE_DUPLICATES _all)
        list(SORT _all)
    endif ()
    list(JOIN _all "," _all)
    file(WRITE "${marker}" "${recipe_hash}\n${_all}\n")
endfunction()
