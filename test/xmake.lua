local pg_url = os.getenv("WFPG_TEST_URL") or ""
local pg_ssl_url = os.getenv("WFPG_TEST_SSL_URL") or ""

local unit_tests = {
    {name = "test_main", file = "test_main.cc"},
    {name = "test_request", file = "test_request.cc"},
    {name = "test_array", file = "test_array.cc"},
    {name = "test_scalar", file = "test_scalar.cc"},
    {name = "test_fuzzer", file = "test_fuzzer.cc"},
    {name = "test_abstractions", file = "test_abstractions.cc"},
    {
        name = "test_scram",
        file = "test_scram.cc",
        includedirs = {"../src/auth"},
        ldflags = {"-Wl,--wrap=PKCS5_PBKDF2_HMAC", "-Wl,--wrap=epoll_wait"},
        live_args = (pg_url ~= "") and (pg_ssl_url ~= "" and {pg_url, pg_ssl_url} or {pg_url}) or nil
    },
}

local integration_tests = {
    {name = "test_prepare", file = "test_prepare.cc", needs_url = true},
    {name = "test_integration", file = "test_integration.cc", needs_url = true},
    {name = "test_cancel", file = "test_cancel.cc", needs_url = true},
    {name = "test_dispatch", file = "test_dispatch.cc", needs_url = true},
    {name = "test_notify", file = "test_notify.cc", needs_url = true},
    {name = "test_copy", file = "test_copy.cc", needs_url = true},
    {name = "test_reconnect", file = "test_reconnect.cc", needs_url = true},
    {name = "test_startup_params", file = "test_startup_params.cc", needs_url = true},
    {name = "test_command_tag", file = "test_command_tag.cc", needs_url = true},
    {name = "test_types", file = "test_types.cc", needs_url = true},
    {name = "test_disconnect_factory", file = "test_disconnect_factory.cc", needs_url = true},
    {name = "test_notice", file = "test_notice.cc", needs_url = true},
    {name = "test_ssl", file = "test_ssl.cc", needs_ssl_url = true},
    {name = "test_protocol_negotiation", file = "test_protocol_negotiation.cc", needs_url = true},
    {name = "test_state", file = "test_state.cc", needs_url = true},
    {name = "test_error_codes", file = "test_error_codes.cc", needs_url = true},
}

local function configure_common(spec)
    set_kind("binary")
    set_languages("cxx11")
    add_deps("wf_postgres")
    add_packages("workflow", "openssl3")
    add_files(spec.file)
    if spec.includedirs then
        add_includedirs(spec.includedirs)
    end
    if spec.ldflags and is_plat("linux") then
        add_defines("WFPG_RUNTIME_PROBE")
        add_ldflags(spec.ldflags, {force = true})
    end
    if is_plat("linux") and is_mode("asan") then
        add_runenvs("LSAN_OPTIONS", "suppressions=" .. os.projectdir() .. "/test/asan.supp")
    end
end

target("bench_rows")
    set_default(false)
    configure_common({file = "bench_rows.cc", includedirs = {"../src/protocol"}})

for _, spec in ipairs(unit_tests) do
    target(spec.name)
        configure_common(spec)
        add_tests("unit", {group = "unit"})
        if spec.live_args then
            add_tests("live", {group = "integration", runargs = spec.live_args})
        end
end

for _, spec in ipairs(integration_tests) do
    target(spec.name)
        configure_common(spec)
        if spec.needs_url and pg_url ~= "" then
            add_tests("live", {group = "integration", runargs = {pg_url}})
            local tls = {test_copy=true, test_notify=true, test_state=true, test_dispatch=true, test_cancel=true, test_reconnect=true}
            if pg_ssl_url ~= "" and tls[spec.name] then
                add_tests("tls", {group = "integration", runargs = {pg_ssl_url}})
            end
        elseif spec.needs_ssl_url and pg_ssl_url ~= "" then
            add_tests("live_direct", {group = "integration", runargs = {pg_ssl_url, "direct"}})
            add_tests("live_default", {group = "integration", runargs = {pg_ssl_url}})
            add_tests("live_conn", {group = "integration", runargs = {pg_ssl_url, "connection"}})
            add_tests("live_disconnect", {group = "integration", runargs = {pg_ssl_url, "connection_disconnect"}})
        end
end
