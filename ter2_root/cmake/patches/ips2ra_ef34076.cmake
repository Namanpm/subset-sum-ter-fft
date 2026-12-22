# TER donor patch for IPS2Ra ef3407632348f58a6ab75832a749cde99f3b9ad8, run by
# FetchContent as PATCH_COMMAND in the extracted source directory.  Two fixes,
# both in parallelGetLevels (include/ips2ra/sampling.hpp):
#
#   1. Missed stripe boundaries.  Each worker reports whether its own stripe is
#      sorted; upstream returns "already sorted" when every stripe is, without
#      comparing the last key of one stripe with the first key of the next.
#      Input made of individually sorted, mutually out-of-order stripes is
#      returned unsorted.  The patch also checks every stripe boundary.
#   2. Data race.  The per-stripe flags are a std::vector<bool>, so concurrent
#      writes by different workers touch the same word.  The patch stores one
#      char per stripe (three declarations: ips2ra_fwd.hpp, sampling.hpp,
#      parallel.hpp).
#
# Every replacement must match exactly once, or the configure fails.  A tree
# already patched (marker present) is left alone, so re-running is harmless.
set(marker "TER patch ef34076-stripe-boundary")

function(ter_patch file)
    file(READ "${file}" text)
    if(text MATCHES "${marker}")
        return()
    endif()
    math(EXPR last "${ARGC} - 1")
    foreach(i RANGE 1 ${last} 2)
        math(EXPR j "${i} + 1")
        set(old "${ARGV${i}}")
        set(new "${ARGV${j}}")
        string(FIND "${text}" "${old}" first)
        string(FIND "${text}" "${old}" again REVERSE)
        if(first EQUAL -1 OR NOT first EQUAL again)
            message(FATAL_ERROR "IPS2Ra patch: expected exactly one match in ${file}:\n${old}")
        endif()
        string(REPLACE "${old}" "${new}" text "${text}")
    endforeach()
    # file(WRITE) emits CRLF on Windows; keep the donor's LF endings.  Under
    # @ONLY, @AT@ is the only substitution, and it restores each '@'.
    set(AT "@")
    string(REPLACE "@" "@AT@" text "// ${marker}\n${text}")
    file(CONFIGURE OUTPUT "${file}" CONTENT "${text}" @ONLY NEWLINE_STYLE UNIX)
endfunction()

ter_patch("include/ips2ra/ips2ra_fwd.hpp"
    "std::vector<bool>& sorted_tmp, int id,"
    "std::vector<char>& sorted_tmp, int id,")

ter_patch("include/ips2ra/parallel.hpp"
    "std::vector<bool> sorted_store(thread_pool_.numThreads());"
    "std::vector<char> sorted_store(thread_pool_.numThreads());")

ter_patch("include/ips2ra/sampling.hpp"
    "std::vector<bool>& sorted_tmp, int id,"
    "std::vector<char>& sorted_tmp, int id,"
    "        const bool all_sorted = std::all_of(sorted_tmp.begin(), sorted_tmp.end(),
                                            [](const bool& a) { return a; });
"
    "        bool all_sorted = std::all_of(sorted_tmp.begin(), sorted_tmp.end(),
                                      [](const char a) { return a != 0; });
        // TER patch: sorted stripes form a sorted array only if every stripe
        // boundary is ordered as well.
        for (int i = 1; all_sorted && i < num_threads && stripe * i < n; ++i) {
            all_sorted = !(extractor(*(begin + stripe * i)) < extractor(*(begin + (stripe * i - 1))));
        }
")
