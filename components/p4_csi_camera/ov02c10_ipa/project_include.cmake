# esp_ipa converts the JSON files in this list to C (see esp_ipa/CMakeLists.txt).
idf_build_set_property(ESP_IPA_JSON_CONFIG_FILE_PATH "${CMAKE_CURRENT_LIST_DIR}/ov02c10_default.json" APPEND)
