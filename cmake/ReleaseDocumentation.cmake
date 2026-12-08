set(release_documentation_layout user-v1)
set(release_documents
    docs/user_guide/cli.md
    docs/user_guide/gpu-backends.md
    docs/user_guide/portable-libraries.md
    docs/user_guide/portable-projects.md
    docs/user_guide/quick-start.md
    docs/user_guide/reference/api.md
    docs/user_guide/reference/benchmark-metrics.md
    docs/user_guide/smart-crop.md
    docs/user_guide/web-ui.md
)

function(release_stage_documentation repo stage commit)
    set(online_documents
        docs/README.md
        docs/archive/README.md
        "${MOSAICRAFT_RELEASE_NOTES}"
        docs/archive/test_results/performance/README.md
        docs/archive/test_results/performance/backend-retest-20261118.md
        docs/archive/test_results/performance/backend-scale-20261118.md
        docs/archive/test_results/studies/portable-paths.md
        docs/development/architecture/portable-gpu.md
        docs/development/architecture/smart-crop.md
        docs/development/building/cuda.md
        docs/development/building/environment.md
        docs/development/building/packaging.md
    )
    # Keep offline navigation and retain source-only links at the packaged revision.
    set(online "https://github.com/CialloKing/Mosaicraft/blob/${commit}")
    foreach(document IN ITEMS README.md README.en.md ${release_documents})
        get_filename_component(directory "${repo}/${document}" DIRECTORY)
        file(READ "${repo}/${document}" content)
        foreach(target IN LISTS online_documents)
            file(RELATIVE_PATH relative "${directory}" "${repo}/${target}")
            string(REPLACE "](${relative})" "](${online}/${target})" content "${content}")
            string(REPLACE "](${relative}#" "](${online}/${target}#" content "${content}")
        endforeach()
        file(WRITE "${stage}/${document}" "${content}")
    endforeach()
endfunction()
