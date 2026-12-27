add_library(lbug_fts_utils
        OBJECT
        boolean_query.cpp
        edit_distance.cpp
        fts_utils.cpp
        unicode_tokenizer.cpp)

set(FTS_EXTENSION_OBJECT_FILES
        ${FTS_EXTENSION_OBJECT_FILES} $<TARGET_OBJECTS:lbug_fts_utils>
        PARENT_SCOPE)
