add_library(lbug_fts_function
        OBJECT
        boolean_search.cpp
        create_fts_index.cpp
        drop_fts_index.cpp
        fts_explain.cpp
        fts_config.cpp
        fts_index_utils.cpp
        query_fts_index.cpp
        query_fts_bind_data.cpp
        stem.cpp
        tokenize.cpp)

set(FTS_EXTENSION_OBJECT_FILES
        ${FTS_EXTENSION_OBJECT_FILES} $<TARGET_OBJECTS:lbug_fts_function>
        PARENT_SCOPE)
