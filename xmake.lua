set_xmakever('3.0.1')
set_project('SkyrimVR-HMD_HUD')
set_version(os.getenv('CLIBDT_PROJECT_VERSION') or '1.0.0')
set_languages('c++23')
add_rules('mode.debug', 'mode.release', 'mode.releasedbg')
set_policy('package.requires_lock', true)

-- Packages for the ImGui VR Helper client (must be outside any target)
add_requires('imgui', { configs = { dx11 = true, win32 = true } })
add_requires('nlohmann_json')

local shared = os.getenv('CLIBDT_COMMONLIB_SOURCE')
includes(path.join(shared, 'xmake.lua'))
target('commonlibsse-ng')
    before_config(function(target)
        local header = target:pcheaderfile('cxx')
        if header then target:pcheaderfile_set('cxx', path.absolute(header)) end
    end)
target_end()
target('SkyrimVR-HMD_HUD')
    add_deps('commonlibsse-ng')
    local runtime = 'se_ae'
    if has_config('skyrim_vr') then runtime = 'vr'
    elseif has_config('skyrim_ae') and not has_config('skyrim_se') then runtime = 'ae'
    elseif has_config('skyrim_se') and not has_config('skyrim_ae') then runtime = 'se' end
    add_rules('commonlibsse-ng.plugin', {name='SkyrimVR-HMD_HUD', author='Uvithryn', description=os.getenv('CLIBDT_PROJECT_DESCRIPTION') or 'Tethers the HUD to your HMD like fighter pilots, Master Chief, and Iron Man.', runtime=runtime})
    add_files('src/**.cpp')
    add_headerfiles('src/**.h')
    add_includedirs('src')

    -- ImGui VR Helper client API (vendored, LGPL-3.0) and its dependencies
    add_packages('imgui', 'nlohmann_json')
    add_includedirs('extern/imgui-vr-helper/api')
    add_syslinks('d3d11', 'dxgi', 'd3dcompiler', 'user32')

    for _, variable in ipairs({'CLIBDT_CLIBUTIL_SOURCE', 'CLIBDT_XBYAK_SOURCE'}) do
        local root = os.getenv(variable)
        if root and #root > 0 then
            for _, include in ipairs({root, path.join(root, 'include'), path.join(root, 'include/CLIBUtil/detail')}) do
                if os.isdir(include) then add_includedirs(include) end
            end
        end
    end
target_end()