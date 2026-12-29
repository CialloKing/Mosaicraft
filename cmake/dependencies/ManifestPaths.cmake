include_guard(GLOBAL)

# Supplemental desktop archives may build a tag that predates cmake/manifests.
# Keep every lock in the selected checkout, including when SOURCE_DIR differs.
function(mosaicraft_manifest_dir out repo)
    if(IS_DIRECTORY "${repo}/cmake/manifests")
        set(${out} "${repo}/cmake/manifests" PARENT_SCOPE)
    else()
        set(${out} "${repo}/cmake" PARENT_SCOPE)
    endif()
endfunction()
