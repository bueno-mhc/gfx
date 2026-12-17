# Toolchain defect detectors. Each test PASSES while the defect it describes still exists, which
# justifies the matching workaround. When one starts FAILING, the toolchain was fixed: remove the
# workaround named in the comment and this test.
if(NOT (MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"))
    return()
endif()

# GCC 16 at -O2 (jump threading) miscompiles a loop nest that a goto from another branch enters (stb_image's HDR loader):
# the rows past the first are written at twice their offset. The program exits 0 while it reads its rows back wrong.
# Workaround: -fno-thread-jumps on source/assets/import/stb_image_codec.cpp (source/assets/CMakeLists.txt).
add_executable(gfx_toolchain_defect_jump_threading jump_threading_loop_entered_by_goto.cpp)
target_compile_features(gfx_toolchain_defect_jump_threading PRIVATE cxx_std_23)
set_target_properties(gfx_toolchain_defect_jump_threading PROPERTIES CXX_SCAN_FOR_MODULES OFF)
# After the configuration's flags, so -O2 is the level in every configuration.
target_compile_options(gfx_toolchain_defect_jump_threading PRIVATE -O2)
add_test(NAME CompilerDefect.JumpThreadingMiscompilesALoopEnteredByAGoto COMMAND gfx_toolchain_defect_jump_threading)

# MinGW's libstdc++ reads std::filesystem::last_write_time through _wstat64, in whole seconds: a file written twice within a
# second with the same size looks unchanged. The program exits 0 while every write time it reads is a whole second.
# Workaround: gfx::file_stamp (source/core/file_stamp.cppm) in the hot reloads' watchers (assets, animation, shaders).
add_executable(gfx_toolchain_defect_last_write_time last_write_time_whole_seconds.cpp)
target_compile_features(gfx_toolchain_defect_last_write_time PRIVATE cxx_std_23)
set_target_properties(gfx_toolchain_defect_last_write_time PROPERTIES CXX_SCAN_FOR_MODULES OFF)
add_test(NAME StandardLibraryDefect.LastWriteTimeHasWholeSeconds COMMAND gfx_toolchain_defect_last_write_time
         WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# GCC replaces a compiled module file by writing "<file>~", deleting "<file>" and renaming: on Windows, while another
# process holds the old file open (as a compiler reading it does), the rename fails — "failed to write compiled module: File
# exists" — and the build stops. The program compiles a module, holds its compiled file, compiles it again: exits 0 while
# that fails with the message. Workaround: gfx_compile_launcher (cmake/tools/compile_launcher.cpp, GfxCompileLauncher.cmake),
# which runs the compile again while the message comes back; its test holds the file for 0.6 s and expects a retried success.
add_executable(gfx_toolchain_defect_module_write module_write_held_file.cpp)
target_compile_features(gfx_toolchain_defect_module_write PRIVATE cxx_std_23)
set_target_properties(gfx_toolchain_defect_module_write PROPERTIES CXX_SCAN_FOR_MODULES OFF)
add_test(NAME CompilerDefect.ModuleWriteFailsWhileTheOldFileIsHeld
         COMMAND gfx_toolchain_defect_module_write --defect ${CMAKE_CXX_COMPILER} unused ${CMAKE_CURRENT_BINARY_DIR}/module_write)
if(GFX_COMPILE_LAUNCHER_PROGRAM)
    add_test(NAME CompileLauncher.RetriesModuleWritesWhileTheOldFileIsHeld
             COMMAND gfx_toolchain_defect_module_write --launcher ${CMAKE_CXX_COMPILER} ${GFX_COMPILE_LAUNCHER_PROGRAM}
                     ${CMAKE_CURRENT_BINARY_DIR}/module_write)
endif()

# Workaround: -Wl,--allow-multiple-definition in cmake/GfxProjectOptions.cmake.
gfx_add_compilation_failure_test(ImportStdDuplicatesStaticLocals
    SOURCES import_std_first_formatter.cpp import_std_second_formatter.cpp
    EXPECTED_DIAGNOSTIC "multiple definition of"
    WITHOUT_PROJECT_OPTIONS)
# Optimized builds fold this particular static local away; -O0 reproduces the defect in every configuration.
target_compile_options(gfx_compilation_failure_ImportStdDuplicatesStaticLocals PRIVATE -O0)

# Workaround: source/include/gfx/windows_headers.hpp.
gfx_add_compilation_failure_test(WindowsHeadersConflictWithModules
    SOURCES windows_headers_with_modules.cpp
    EXPECTED_DIAGNOSTIC "conflicting language linkage for imported declaration"
    WITHOUT_PROJECT_OPTIONS)

# A class declared in one module partition and defined in another cannot have a capturing lambda in an
# in-class constructor: the defining partition's module file cannot be read back.
# Workaround: a private static [[noreturn]] function instead of the lambda
# (RenderingPartRecorder::reject in source/interface/recorder.cppm; :command_buffer declares the class).
gfx_add_compilation_failure_test(LambdaInConstructorCorruptsModuleFile
    SOURCES lambda_in_constructor_importer.cpp
    MODULES lambda_in_constructor_primary.cppm lambda_in_constructor_declaration.cppm lambda_in_constructor_module.cppm
    EXPECTED_DIAGNOSTIC "failed to read compiled module"
    WITHOUT_PROJECT_OPTIONS)

# A constructor defined in a module implementation unit, of a class declared in an internal partition,
# crashes GCC 16 (segmentation fault at the end of its mem-initializer list) when it default-initializes
# a member of a class template specialization from another module (a member no initializer names).
# Workaround: such classes are declared in the implementation unit that defines them
# (source/backends/vulkan/vulkan_synchronization.cpp); value-initializing the member in the class
# (`FenceHandle m_handle{};`) avoids it too.
gfx_add_compilation_failure_test(MemberInitializerOfPartitionClassCrashesCompiler
    SOURCES member_initializer_definition.cpp member_initializer_importer.cpp
    MODULES member_initializer_primary.cppm member_initializer_base.cppm
            member_initializer_declaration.cppm
    EXPECTED_DIAGNOSTIC "internal compiler error"
    WITHOUT_PROJECT_OPTIONS)

# HandleTable::find() or remove() instantiated in a module interface, for a tag of another module and a
# record pointing to a class of the instantiating module, makes the module file unreadable for importers
# ("failed to read compiled module cluster N: Bad file data").
# Workaround: such uses live in module implementation units (the Vulkan backend's .cpp files,
# tests/platform/fake_platform.cpp).
gfx_add_compilation_failure_test(TableLookupInModuleInterfaceCorruptsModuleFile
    SOURCES table_lookup_importer.cpp
    MODULES table_lookup_holder.cppm
    EXPECTED_DIAGNOSTIC "failed to read compiled module"
    LIBRARIES gfx::platform
    WITHOUT_PROJECT_OPTIONS)

# A block-scope using-declaration of another module's enumeration (`using platform::Button;`) in a consteval
# function of a module interface crashes GCC 16 while it writes the module file (internal compiler error in
# import_entity_module). A using-declaration of a function, or the same function inline (not consteval), is fine.
# Workaround: the enumeration named in full (navigation_bindings::gamepad() in source/ui/platform/ui_platform.cppm).
gfx_add_compilation_failure_test(UsingDeclarationOfImportedEnumerationCrashesCompiler
    SOURCES using_declaration_importer.cpp
    MODULES using_declaration_enumerations.cppm using_declaration_function.cppm
    EXPECTED_DIAGNOSTIC "internal compiler error"
    WITHOUT_PROJECT_OPTIONS)

# A handle (gfx::Handle<Tag>) whose tag a module declares, instantiated by a second module (std::optional members)
# and by a partition of a third (a braced default initializer and a defaulted comparison of a struct holding one),
# makes the partition's module file unreadable for its primary interface ("failed to read compiled module cluster
# N: Bad file data"); reading on, an implementation unit of that module may crash GCC (internal compiler error in
# finish_member_declaration).
# Workaround: every handle explicitly instantiated in the module that declares its tag (the end of
# source/physics/handles.cppm), so that importers share one instantiation.
gfx_add_compilation_failure_test(HandleInstantiatedInSeveralModulesCorruptsModuleFile
    SOURCES handle_instantiation_importer.cpp
    MODULES handle_instantiation_primary.cppm handle_instantiation_key.cppm handle_instantiation_context.cppm
            handle_instantiation_handles.cppm
    EXPECTED_DIAGNOSTIC "failed to read compiled module"
    LIBRARIES gfx::core
    WITHOUT_PROJECT_OPTIONS)
