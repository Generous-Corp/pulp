# Writes a patched header with LF line endings on every platform.
# file(WRITE) opens its stream in text mode, so on Windows every "\n" it
# writes becomes "\r\n" and the patched header no longer matches the bytes
# every other platform produces. file(CONFIGURE) with NEWLINE_STYLE opens the
# stream in binary mode. Its template is a single @ONLY reference, so the text
# is inserted verbatim: @VAR@, ${VAR} and #cmakedefine lines inside the
# header are not expanded. The template line gets the one trailing newline, so
# the text's own final newline is removed first.
function(_pulp_choc_write_header path text)
    string(LENGTH "${text}" _pulp_choc_length)
    if(_pulp_choc_length EQUAL 0)
        message(FATAL_ERROR "Pulp: refusing to write an empty CHOC header: ${path}")
    endif()
    math(EXPR _pulp_choc_last "${_pulp_choc_length} - 1")
    string(SUBSTRING "${text}" ${_pulp_choc_last} 1 _pulp_choc_tail)
    if(NOT _pulp_choc_tail STREQUAL "\n")
        message(FATAL_ERROR
            "Pulp: patched CHOC header does not end with a newline, so it cannot be written byte for byte: ${path}")
    endif()
    string(SUBSTRING "${text}" 0 ${_pulp_choc_last} _pulp_choc_body)
    file(CONFIGURE OUTPUT "${path}" CONTENT "@_pulp_choc_body@" @ONLY NEWLINE_STYLE UNIX)
endfunction()

# Reads a header into <text_var> and sets <crlf_var> when the file on disk
# carries CRLF line endings. file(READ) folds CRLF to LF, so the text alone
# cannot tell a header an earlier Windows configure wrote through a text-mode
# stream from one with LF endings; the patches use the flag to rewrite such a
# header with LF even when every replacement is already applied.
function(_pulp_choc_read_header path text_var crlf_var)
    file(READ "${path}" _pulp_choc_read_text)
    file(SIZE "${path}" _pulp_choc_read_bytes)
    string(LENGTH "${_pulp_choc_read_text}" _pulp_choc_read_chars)
    set(_pulp_choc_read_flag FALSE)
    if(_pulp_choc_read_bytes GREATER _pulp_choc_read_chars)
        set(_pulp_choc_read_flag TRUE)
    endif()
    string(REPLACE "\r\n" "\n" _pulp_choc_read_text "${_pulp_choc_read_text}")
    set(${text_var} "${_pulp_choc_read_text}" PARENT_SCOPE)
    set(${crlf_var} ${_pulp_choc_read_flag} PARENT_SCOPE)
endfunction()

# Applies one reviewed replacement to the header text held in <text_var>.
# Text that already carries the replacement is accepted unchanged, so a second
# configure is a no-op; text that carries neither form stops the configure,
# because a silently skipped patch leaves a header that compiles but misbehaves.
function(_pulp_choc_apply_patch text_var patch_name original patched)
    string(FIND "${${text_var}}" "${patched}" _pulp_choc_patch_done)
    if(NOT _pulp_choc_patch_done EQUAL -1)
        return()
    endif()
    string(FIND "${${text_var}}" "${original}" _pulp_choc_patch_at)
    if(_pulp_choc_patch_at EQUAL -1)
        message(FATAL_ERROR
            "Pulp: CHOC ${patch_name} no longer matches the reviewed source; update or retire Pulp's patch")
    endif()
    string(REPLACE "${original}" "${patched}" _pulp_choc_patch_text "${${text_var}}")
    set(${text_var} "${_pulp_choc_patch_text}" PARENT_SCOPE)
endfunction()

function(pulp_patch_choc_v8 choc_source_dir)
    set(_pulp_choc_v8_header "${choc_source_dir}/choc/javascript/choc_javascript_V8.h")

    # Pulp's pinned CHOC always ships this header and the patch runs for every
    # configure, so a missing header means the pin moved, not that V8 is off.
    if(NOT EXISTS "${_pulp_choc_v8_header}")
        message(FATAL_ERROR "Pulp: CHOC V8 header not found for compatibility patch: ${_pulp_choc_v8_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_v8_header}" _pulp_choc_v8 _pulp_choc_v8_crlf)
    set(_pulp_choc_v8_original "${_pulp_choc_v8}")

    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 version include"
"#include \"choc_javascript.h\""
"#include \"choc_javascript.h\"
#include <v8-version.h>")

    # V8 14 removed Context::GetIsolate and requires explicit lambda return
    # types for the module callbacks.
    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 dynamic-import callback"
"        isolate->SetHostImportModuleDynamicallyCallback (+[] (v8::Local<v8::Context> c,
                                                              v8::Local<v8::Data> /*hostOptions*/,
                                                              v8::Local<v8::Value> /*resourceName*/,
                                                              v8::Local<v8::String> specifier,
                                                              v8::Local<v8::FixedArray> /*importAssertions*/)
        {
            return static_cast<V8Context*> (c->GetIsolate()->GetData (0))
                ->loadDynamicModule (c, specifier);
        });"
"        isolate->SetHostImportModuleDynamicallyCallback (+[] (v8::Local<v8::Context> c,
                                                              v8::Local<v8::Data> /*hostOptions*/,
                                                              v8::Local<v8::Value> /*resourceName*/,
                                                              v8::Local<v8::String> specifier,
                                                              v8::Local<v8::FixedArray> /*importAssertions*/)
            -> v8::MaybeLocal<v8::Promise>
        {
            return static_cast<V8Context*> (v8::Isolate::GetCurrent()->GetData (0))
                ->loadDynamicModule (c, specifier);
        });")

    # The replacement keeps the original as its #else branch, so the
    # already-patched check must see the whole guarded block.
    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 UTF-8 string conversion"
"        auto len = s.Utf8Length (isolate);
        result.resize (static_cast<std::string::size_type> (len));
        s.WriteUtf8 (isolate, result.data(), len);"
"       #if defined(V8_MAJOR_VERSION) && V8_MAJOR_VERSION >= 14
        auto len = s.Utf8LengthV2 (isolate);
        result.resize (static_cast<std::string::size_type> (len));
        s.WriteUtf8V2 (isolate, result.data(), static_cast<size_t> (len), v8::String::WriteFlags::kNone);
       #else
        auto len = s.Utf8Length (isolate);
        result.resize (static_cast<std::string::size_type> (len));
        s.WriteUtf8 (isolate, result.data(), len);
       #endif")

    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 static-module instantiate callback"
"        auto ok = mod.ToLocalChecked()->InstantiateModule (localContext, +[] (v8::Local<v8::Context> c, v8::Local<v8::String> specifier,
                                                                              v8::Local<v8::FixedArray>, v8::Local<v8::Module>)
        {
            return static_cast<V8Context*> (c->GetIsolate()->GetData (0))
                ->loadStaticModule (c, specifier);
        });"
"        auto ok = mod.ToLocalChecked()->InstantiateModule (localContext, +[] (v8::Local<v8::Context> c, v8::Local<v8::String> specifier,
                                                                              v8::Local<v8::FixedArray>, v8::Local<v8::Module>)
            -> v8::MaybeLocal<v8::Module>
        {
            return static_cast<V8Context*> (v8::Isolate::GetCurrent()->GetData (0))
                ->loadStaticModule (c, specifier);
        });")

    # v8ToChoc collects property values inside an Array::Iterate callback and
    # converts them after it returns. Since V8 15.4 Iterate runs the callback in
    # its own HandleScope, so those Locals dangle and the next conversion reads
    # freed handle slots (SIGBUS in KeyAccumulator). Iterate also forbids the JS
    # execution a getter can trigger through Get(). Walk the names by index.
    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 v8ToChoc property walk"
"                using IteratorType = decltype (iterator);

                propNames.ToLocalChecked()->Iterate (c, +[] (uint32_t, v8::Local<v8::Value> key, void* i)
                {
                    (*static_cast<IteratorType*> (i)) (key);
                    return v8::Array::CallbackResult::kContinue;
                },
                std::addressof (iterator));"
"                auto names = propNames.ToLocalChecked();

                for (uint32_t i = 0; i < names->Length(); ++i)
                {
                    auto key = names->Get (c, i);

                    if (! key.IsEmpty())
                        iterator (key.ToLocalChecked());
                }")

    # V8 16 returns the callback's data as Local<Data>. registerFunction stores an
    # Int32 there, so the cast is exact; older V8 already returns Local<Value>.
    _pulp_choc_apply_patch(_pulp_choc_v8 "V8 native-callback data"
"        auto data = info.Data()->Int32Value (localContext);"
"        auto data = info.Data().As<v8::Value>()->Int32Value (localContext);")

    if(_pulp_choc_v8_crlf OR NOT _pulp_choc_v8 STREQUAL _pulp_choc_v8_original)
        _pulp_choc_write_header("${_pulp_choc_v8_header}" "${_pulp_choc_v8}")
        message(STATUS "Pulp: applied CHOC V8 compatibility patch")
    endif()
endfunction()

function(pulp_patch_choc_json_number_exponent choc_source_dir)
    set(_pulp_choc_json_header
        "${choc_source_dir}/choc/text/choc_JSON.h")
    if(NOT EXISTS "${_pulp_choc_json_header}")
        message(FATAL_ERROR
            "Pulp: CHOC JSON header not found for standards patch: ${_pulp_choc_json_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_json_header}" _pulp_choc_json _pulp_choc_json_crlf_exp)
    set(_pulp_choc_json_original
"                    hadExponent = true;
                    popIf ('-');
                    continue;")
    set(_pulp_choc_json_patched
"                    hadExponent = true;
                    if (! popIf ('-'))
                        popIf ('+');
                    continue;")

    string(FIND "${_pulp_choc_json}" "${_pulp_choc_json_patched}"
        _pulp_choc_json_patched_position)
    if(NOT _pulp_choc_json_patched_position EQUAL -1)
        if(_pulp_choc_json_crlf_exp)
            _pulp_choc_write_header("${_pulp_choc_json_header}" "${_pulp_choc_json}")
        endif()
        return()
    endif()

    string(FIND "${_pulp_choc_json}" "${_pulp_choc_json_original}"
        _pulp_choc_json_original_position)
    if(_pulp_choc_json_original_position EQUAL -1)
        message(FATAL_ERROR
            "Pulp: CHOC JSON exponent parser no longer matches the reviewed source; update or retire Pulp's standards patch")
    endif()

    string(REPLACE "${_pulp_choc_json_original}" "${_pulp_choc_json_patched}"
        _pulp_choc_json "${_pulp_choc_json}")
    _pulp_choc_write_header("${_pulp_choc_json_header}" "${_pulp_choc_json}")
    message(STATUS "Pulp: applied CHOC JSON positive-exponent patch")
endfunction()

function(pulp_patch_choc_json_number_token_hook choc_source_dir)
    set(_pulp_choc_json_header "${choc_source_dir}/choc/text/choc_JSON.h")
    if(NOT EXISTS "${_pulp_choc_json_header}")
        message(FATAL_ERROR "Pulp: CHOC JSON header not found for numeric token hook")
    endif()
    _pulp_choc_read_header("${_pulp_choc_json_header}" _pulp_choc_json _pulp_choc_json_crlf)
    set(_pulp_choc_json_before "${_pulp_choc_json}")

    _pulp_choc_apply_patch(_pulp_choc_json "JSON numeric token declaration"
[==[[[nodiscard]] value::Value parseValue (std::string_view);]==]
[==[[[nodiscard]] value::Value parseValue (std::string_view);

/// Optional exact-number conversion, before the default signed/double conversion.
/// The token excludes the sign; negative reports whether a minus was consumed.
using NumberTokenParser = value::Value (*) (std::string_view token, bool negative);
[[nodiscard]] value::Value parseWithNumberTokenParser (std::string_view, NumberTokenParser);]==])

    _pulp_choc_apply_patch(_pulp_choc_json "JSON numeric token parser state"
[==[inline value::Value parse (text::UTF8Pointer text, bool parseBareValue)
{
    struct Parser
    {
        text::UTF8Pointer source, current;]==]
[==[inline value::Value parseWithNumberTokenParser (text::UTF8Pointer text, bool parseBareValue,
                                                    NumberTokenParser numberTokenParser)
{
    struct Parser
    {
        text::UTF8Pointer source, current;
        NumberTokenParser numberTokenParser;]==])

    _pulp_choc_apply_patch(_pulp_choc_json "JSON exact numeric token dispatch"
[==[                    current = lastPos;
                    char* endOfParsedNumber = nullptr;]==]
[==[                    current = lastPos;
                    if (numberTokenParser != nullptr)
                        return numberTokenParser (
                            std::string_view (startPos.data(),
                                              static_cast<size_t> (lastPos.data() - startPos.data())),
                            negate);
                    char* endOfParsedNumber = nullptr;]==])

    _pulp_choc_apply_patch(_pulp_choc_json "JSON numeric token initialization"
[==[    Parser p { text, text };
    return parseBareValue ? p.parseValue()
                          : p.parseTopLevel();
}]==]
[==[    Parser p { text, text, numberTokenParser };
    return parseBareValue ? p.parseValue()
                          : p.parseTopLevel();
}

inline value::Value parse (text::UTF8Pointer text, bool parseBareValue)
{
    return parseWithNumberTokenParser (text, parseBareValue, nullptr);
}

inline value::Value parseWithNumberTokenParser (std::string_view text, NumberTokenParser parser)
{
    const std::string terminated (text);
    if (auto error = text::findInvalidUTF8Data (terminated.data(), terminated.size()))
        throwParseError ("Illegal UTF8 data", text::UTF8Pointer (terminated.c_str()), text::UTF8Pointer (error));
    return parseWithNumberTokenParser (text::UTF8Pointer (terminated.c_str()), false, parser);
}]==])

    if(_pulp_choc_json_crlf OR NOT _pulp_choc_json STREQUAL _pulp_choc_json_before)
        _pulp_choc_write_header("${_pulp_choc_json_header}" "${_pulp_choc_json}")
        message(STATUS "Pulp: applied CHOC exact numeric token hook")
    endif()
endfunction()

# choc::json::parse(std::string_view) and parseValue(std::string_view) both go
# through the (pointer, length) overload, which validated `length` bytes and then
# parsed until a null terminator. A view with no terminator was read past its
# end. The overload now validates and parses an owned, terminated copy. Parsed
# values own their strings and ParseError holds a line and column, so nothing
# returned refers to the copy. The UTF8Pointer overloads take a terminated string
# by contract and are unchanged.
function(pulp_patch_choc_json_bounded_input choc_source_dir)
    set(_pulp_choc_json_header "${choc_source_dir}/choc/text/choc_JSON.h")
    if(NOT EXISTS "${_pulp_choc_json_header}")
        message(FATAL_ERROR "Pulp: CHOC JSON header not found for the bounded-input patch")
    endif()
    _pulp_choc_read_header("${_pulp_choc_json_header}" _pulp_choc_json _pulp_choc_json_crlf)
    set(_pulp_choc_json_before "${_pulp_choc_json}")

    _pulp_choc_apply_patch(_pulp_choc_json "JSON length-bounded parse"
[==[    if (auto error = text::findInvalidUTF8Data (text, numbytes))
        throwParseError ("Illegal UTF8 data", text::UTF8Pointer (text), text::UTF8Pointer (error));

    return parse (text::UTF8Pointer (text), parseBareValue);]==]
[==[    // The parser stops at a null, which the caller's buffer need not contain.
    const std::string bounded (text, numbytes);

    if (auto error = text::findInvalidUTF8Data (bounded.data(), bounded.size()))
        throwParseError ("Illegal UTF8 data", text::UTF8Pointer (bounded.c_str()), text::UTF8Pointer (error));

    return parse (text::UTF8Pointer (bounded.c_str()), parseBareValue);]==])

    if(_pulp_choc_json_crlf OR NOT _pulp_choc_json STREQUAL _pulp_choc_json_before)
        _pulp_choc_write_header("${_pulp_choc_json_header}" "${_pulp_choc_json}")
        message(STATUS "Pulp: applied CHOC JSON bounded-input patch")
    endif()
endfunction()

# parseString() collected characters in a std::ostringstream, which catches a
# failed allocation and drops the rest of the text, so a string came back cut
# short as if it had been read. A std::string throws std::bad_alloc instead.
function(pulp_patch_choc_json_whole_strings choc_source_dir)
    set(_pulp_choc_json_header "${choc_source_dir}/choc/text/choc_JSON.h")
    if(NOT EXISTS "${_pulp_choc_json_header}")
        message(FATAL_ERROR "Pulp: CHOC JSON header not found for the whole-strings patch")
    endif()
    _pulp_choc_read_header("${_pulp_choc_json_header}" _pulp_choc_json _pulp_choc_json_crlf)
    set(_pulp_choc_json_before "${_pulp_choc_json}")

    _pulp_choc_apply_patch(_pulp_choc_json "JSON string buffer"
[==[            std::ostringstream s (std::ios::binary);

            for (;;)
            {
                auto charStart = current;]==]
[==[            std::string s;

            for (;;)
            {
                auto charStart = current;]==])
    _pulp_choc_apply_patch(_pulp_choc_json "JSON string append"
[==[                    s << utf8Bytes[i];
            }

            return s.str();]==]
[==[                    s.push_back (utf8Bytes[i]);
            }

            return s;]==])

    if(_pulp_choc_json_crlf OR NOT _pulp_choc_json STREQUAL _pulp_choc_json_before)
        _pulp_choc_write_header("${_pulp_choc_json_header}" "${_pulp_choc_json}")
        message(STATUS "Pulp: applied CHOC JSON whole-strings patch")
    endif()
endfunction()

# CHOC compiles QuickJS's stack check out under MSVC, so JS_SetMaxStackSize
# does nothing there and unbounded JS recursion exhausts the C stack and kills
# the process instead of throwing InternalError("stack overflow"). The check
# only needs the current stack position, which MSVC exposes as
# _AddressOfReturnAddress() where the other compilers use
# __builtin_frame_address (clang-cl keeps the builtin).
function(pulp_patch_choc_quickjs_msvc_stack_check choc_source_dir)
    set(_pulp_choc_qjs_header "${choc_source_dir}/choc/javascript/choc_javascript_QuickJS.h")
    if(NOT EXISTS "${_pulp_choc_qjs_header}")
        message(FATAL_ERROR "Pulp: CHOC QuickJS header not found for the MSVC stack-check patch")
    endif()
    _pulp_choc_read_header("${_pulp_choc_qjs_header}" _pulp_choc_qjs _pulp_choc_qjs_crlf)
    set(_pulp_choc_qjs_before "${_pulp_choc_qjs}")

    _pulp_choc_apply_patch(_pulp_choc_qjs "QuickJS MSVC intrinsic include"
[==[#include <math.h>
#include <atomic>]==]
[==[#include <math.h>
#include <atomic>
#if defined(_MSC_VER) && ! defined(__clang__)
 #include <intrin.h>
#endif]==])

    _pulp_choc_apply_patch(_pulp_choc_qjs "QuickJS MSVC stack-check switch"
[==[#if ! (defined(EMSCRIPTEN) || CHOC_QUICKJS_NO_STACK_CHECK || _MSC_VER)]==]
[==[#if ! (defined(EMSCRIPTEN) || CHOC_QUICKJS_NO_STACK_CHECK)]==])

    _pulp_choc_apply_patch(_pulp_choc_qjs "QuickJS MSVC stack pointer"
[==[    return (uintptr_t)__builtin_frame_address(0);]==]
[==[#if defined(_MSC_VER) && ! defined(__clang__)
    return (uintptr_t)_AddressOfReturnAddress();
#else
    return (uintptr_t)__builtin_frame_address(0);
#endif]==])

    if(_pulp_choc_qjs_crlf OR NOT _pulp_choc_qjs STREQUAL _pulp_choc_qjs_before)
        _pulp_choc_write_header("${_pulp_choc_qjs_header}" "${_pulp_choc_qjs}")
        message(STATUS "Pulp: applied CHOC QuickJS MSVC stack-check patch")
    endif()
endfunction()

# choc::file::Watcher on macOS stops its FSEventStream in ~Pimpl, but
# FSEventStreamStop and FSEventStreamInvalidate only prevent new callbacks; one
# already running on the stream's dispatch queue keeps going and calls
# watcher.callback on a Watcher that is being freed (an ASan heap-use-after-free
# in Pimpl::sendEvent under HotReloader). The patch drains the serial queue
# after invalidating, which waits for that callback, and tags the queue so a
# Watcher destroyed from inside its own callback skips the drain instead of
# deadlocking.
function(pulp_patch_choc_file_watcher choc_source_dir)
    set(_pulp_choc_watcher_header "${choc_source_dir}/choc/platform/choc_FileWatcher.h")
    if(NOT EXISTS "${_pulp_choc_watcher_header}")
        message(FATAL_ERROR
            "Pulp: CHOC file watcher header not found for lifetime patch: ${_pulp_choc_watcher_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_watcher_header}" _pulp_choc_watcher _pulp_choc_watcher_crlf)
    set(_pulp_choc_watcher_original "${_pulp_choc_watcher}")

    _pulp_choc_apply_patch(_pulp_choc_watcher "file watcher queue tag"
[==[        FSEventStreamSetDispatchQueue (eventStream, dispatchQueue);
        FSEventStreamStart (eventStream);]==]
[==[        // Tags the queue so ~Pimpl can tell when it runs on it.
        dispatch_queue_set_specific (dispatchQueue, this, this, nullptr);
        FSEventStreamSetDispatchQueue (eventStream, dispatchQueue);
        FSEventStreamStart (eventStream);]==])

    _pulp_choc_apply_patch(_pulp_choc_watcher "file watcher drain on destruction"
[==[            FSEventStreamStop (eventStream);
            FSEventStreamInvalidate (eventStream);
            FSEventStreamRelease (eventStream);]==]
[==[            FSEventStreamStop (eventStream);
            FSEventStreamInvalidate (eventStream);
            // Stop and Invalidate schedule no new callbacks but do not wait for
            // one already running on the queue, which reads the Watcher being
            // destroyed. Draining the serial queue waits for it, except when
            // this destructor runs on that queue itself.
            if (dispatchQueue && dispatch_get_specific (this) != this)
                dispatch_sync_f (dispatchQueue, nullptr, [] (void*) {});
            FSEventStreamRelease (eventStream);]==])

    if(_pulp_choc_watcher_crlf OR NOT _pulp_choc_watcher STREQUAL _pulp_choc_watcher_original)
        _pulp_choc_write_header("${_pulp_choc_watcher_header}" "${_pulp_choc_watcher}")
        message(STATUS "Pulp: applied CHOC file watcher lifetime patch")
    endif()
endfunction()

# CHOC's WAV reader. Pulp's own WAV readers decode through dr_wav behind
# wave_layout.hpp and never call it; CHOC's WAV header installs with the SDK,
# so the three patches below protect downstream code that reads WAV through
# CHOC directly.
#
# WAVE_FORMAT_EXTENSIBLE carries two bit counts: wBitsPerSample is the
# container width, which is the sample width the data chunk is laid out in,
# and wValidBitsPerSample only says how many of those bits carry audio (the
# rest are zero). CHOC derives the integer depth from the valid-bits field
# while keeping the container stride, so a 24-valid-bits-in-32-bit-container
# file is read as packed 24-bit at a 4-byte stride: three of every four bytes,
# off by one byte, 256x too loud and sign-garbled. dr_wav and libsndfile scale
# the container value. The patch reads the field and keeps the container width,
# so a CHOC reader reports and scales the container width as Pulp's readers do.
function(pulp_patch_choc_wav_extensible_container_bits choc_source_dir)
    set(_pulp_choc_wav_header
        "${choc_source_dir}/choc/audio/choc_AudioFileFormat_WAV.h")
    if(NOT EXISTS "${_pulp_choc_wav_header}")
        message(FATAL_ERROR
            "Pulp: CHOC WAV header not found for the extensible container-width patch: ${_pulp_choc_wav_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_wav_header}" _pulp_choc_wav _pulp_choc_wav_crlf)
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV extensible container width"
"                    bitsPerSample = readInt<uint16_t>();
                    properties.speakers = getSpeakers (readInt<uint32_t>());"
"                    (void) readInt<uint16_t>(); // wValidBitsPerSample: the container width stays the sample width
                    properties.speakers = getSpeakers (readInt<uint32_t>());")
    _pulp_choc_write_header("${_pulp_choc_wav_header}" "${_pulp_choc_wav}")
    message(STATUS "Pulp: applied CHOC WAV extensible container-width patch")
endfunction()

# A WAV fmt chunk carries both nBlockAlign (the frame stride) and the channel
# count and sample width that imply it. CHOC trusts a non-zero nBlockAlign
# and only derives it when it is zero, so a header declaring two 8-bit
# channels with a block of one byte makes the reader step through the data
# one byte per frame while copying two samples per frame: the last frame of
# each 2048-byte raw block reads past the stack buffer (an AddressSanitizer
# stack-buffer-overflow). A block smaller than its channels' samples cannot
# be laid out, so the patch refuses it; a larger block (padding) stays legal.
function(pulp_patch_choc_wav_block_align_bounds choc_source_dir)
    set(_pulp_choc_wav_header
        "${choc_source_dir}/choc/audio/choc_AudioFileFormat_WAV.h")
    if(NOT EXISTS "${_pulp_choc_wav_header}")
        message(FATAL_ERROR
            "Pulp: CHOC WAV header not found for the block-align patch: ${_pulp_choc_wav_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_wav_header}" _pulp_choc_wav _pulp_choc_wav_crlf)
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV block-align bounds"
"            if (frameStride == 0)
                frameStride = properties.numChannels * (bitsPerSample / 8u);

            sampleStride = bitsPerSample / 8u;"
"            sampleStride = bitsPerSample / 8u;

            if (frameStride == 0)
                frameStride = properties.numChannels * sampleStride;
            else if (frameStride < properties.numChannels * sampleStride)
                throwFormatException(); // a block smaller than its channels' samples cannot be laid out")
    _pulp_choc_write_header("${_pulp_choc_wav_header}" "${_pulp_choc_wav}")
    message(STATUS "Pulp: applied CHOC WAV block-align bounds patch")
endfunction()

# CHOC's WAV metadata readers size their string reads from the chunk header:
# readStringToEndOfChunk computes "chunk end minus position" as unsigned, so a
# chunk whose fixed fields have already run past its declared end (a bext
# chunk shorter than BWAV's 602 fixed bytes) wraps to about 4 GiB and
# std::string::resize asks for it before a byte is read (a libFuzzer
# out-of-memory finding). The patch bounds every metadata read to the bytes
# the stream still holds and to the chunk it belongs to, and keeps a bext
# chunk shorter than its fixed fields as opaque bytes instead of parsing it.
function(pulp_patch_choc_wav_bounded_metadata_reads choc_source_dir)
    set(_pulp_choc_wav_header
        "${choc_source_dir}/choc/audio/choc_AudioFileFormat_WAV.h")
    if(NOT EXISTS "${_pulp_choc_wav_header}")
        message(FATAL_ERROR
            "Pulp: CHOC WAV header not found for the bounded-metadata patch: ${_pulp_choc_wav_header}")
    endif()

    _pulp_choc_read_header("${_pulp_choc_wav_header}" _pulp_choc_wav _pulp_choc_wav_crlf)
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV bounded readString"
"        std::string readString (uint32_t size)
        {
            std::string s;
            s.resize (size);"
"        std::string readString (uint32_t size)
        {
            auto pos = getPosition(); // never size a read past the bytes the stream still holds
            if (pos >= streamEndPosition)
                return {};
            size = static_cast<uint32_t> (std::min<uint64_t> (size, streamEndPosition - pos));
            std::string s;
            s.resize (size);")
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV bounded readStringToEndOfChunk"
"        std::string readStringToEndOfChunk (ChunkRange range)
        {
            return readString (static_cast<uint32_t> (range.getEnd() - getPosition()));
        }"
"        std::string readStringToEndOfChunk (ChunkRange range)
        {
            auto pos = getPosition(); // a chunk whose fixed fields overran it has nothing left to read
            if (pos >= range.getEnd())
                return {};
            return readString (static_cast<uint32_t> (std::min<uint64_t> (range.getEnd() - pos, 0xffffffffu)));
        }")
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV bounded readIntoBase64"
"        template <typename Size>
        std::string readIntoBase64 (Size size)
        {
            std::vector<char> data;
            data.resize (static_cast<size_t>  (size));"
"        template <typename Size>
        std::string readIntoBase64 (Size size)
        {
            auto pos = getPosition(); // never size a read past the bytes the stream still holds
            auto remaining = pos < streamEndPosition ? streamEndPosition - pos : 0u;
            size = static_cast<Size> (std::min<uint64_t> (static_cast<uint64_t> (size), remaining));
            std::vector<char> data;
            data.resize (static_cast<size_t>  (size));")
    _pulp_choc_apply_patch(_pulp_choc_wav "WAV bext minimum size"
"        void readMetadata_BWAV (std::string type, ChunkRange chunkRange)
        {
            auto readUMID = [this]"
"        void readMetadata_BWAV (std::string type, ChunkRange chunkRange)
        {
            if (chunkRange.length < 602) // shorter than BWAV's fixed fields: keep the bytes, do not parse them
            {
                readMetadata_Unknown (type, chunkRange);
                return;
            }

            auto readUMID = [this]")
    _pulp_choc_write_header("${_pulp_choc_wav_header}" "${_pulp_choc_wav}")
    message(STATUS "Pulp: applied CHOC WAV bounded metadata reads patch")
endfunction()
