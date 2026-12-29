#include "game_shaders.hpp"

#include "log.hpp"
#include "shader_bytecode.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace phantom_fx::game_shaders
{
namespace
{
using Microsoft::WRL::ComPtr;

// The shaders the game created, by the object it binds, and the first of each row. Holding them keeps
// their addresses from being reused.
std::shared_mutex mutex;
std::atomic<std::uint64_t> vertexRevision{1}, pixelRevision{1};
std::unordered_map<IUnknown*, const GameShader*> rows;
std::array<ComPtr<ID3D11PixelShader>, std::size(GameShaders)> firsts;
std::unordered_map<IUnknown*, VertexShader> vertexShaders;
std::unordered_map<IUnknown*, DXGI_FORMAT> positionFormats;
std::unordered_map<IUnknown*, std::string> names; // A pixel shader's source name
std::vector<ComPtr<IUnknown>> owners;

// The last pipeline bound and vertex shader looked up on this thread; freed on forget.
struct Looked
{
    std::uint64_t revision{};
    IUnknown* pipeline{};
    VertexShader kind{};
};
thread_local Looked lastVertexLookup;

// What bind_pipeline last told this thread, for DrawnShader to read without a Direct3D call or lock.
struct BoundPixel
{
    std::uint64_t revision{};
    ID3D11DeviceContext* context{};
    ID3D11PixelShader* shader{};
    const GameShader* row{};
    bool known{};
};
struct PixelLookup
{
    std::uint64_t revision{};
    IUnknown* shader{};
    const GameShader* row{};
};
thread_local BoundPixel boundPixel;
thread_local PixelLookup lastPixelLookup;

const GameShader* rowOf(std::string_view checksum)
{
    const auto found = std::ranges::find_if(GameShaders, [&](const GameShader& row) { return checksum == row.checksum; });

    return found != std::end(GameShaders) ? found : nullptr;
}

const GameShader* rainRowOf(std::string_view name)
{
    const auto found = std::ranges::find_if(GameShaders, [&](const GameShader& row) { return row.pass == GamePass::Rain && name.starts_with(row.name); });

    return found != std::end(GameShaders) ? found : nullptr;
}

std::size_t indexOf(const GameShader& row)
{
    return static_cast<std::size_t>(&row - std::begin(GameShaders));
}

VertexShader kindOf(std::string_view code)
{
    if (draw2DSource(code, "_vs.hlsl")) return VertexShader::Draw2D;

    const auto name = sourceName(code, "_vs.hlsl");
    if (name.starts_with("NewTerrain_Depth") || name.starts_with("NewTerrain_Shadow")) return VertexShader::Terrain;
    // The object brush's vegetation: the wave shaders that bend a clump in the wind.
    if (name.find("_wave") != std::string_view::npos) return VertexShader::Vegetation;
    if (name.starts_with("fox3ddf_") || name.starts_with("tpp3ddf_") || name.starts_with("ModelForward_Shadow")) return VertexShader::Model;

    return VertexShader::Other;
}
}

void pixelShaderCreated(const void* code, std::size_t size, IUnknown* shader) noexcept
{
    const auto checksum = dxbcHashOf(code, size);
    if (!checksum || !shader) return;

    try
    {
        // Its source name, whatever else is known of it: the material's technique, for the developer's reports.
        const auto name = sourceName(std::string_view(static_cast<const char*>(code), size), "_ps.hlsl");
        {
            const std::unique_lock lock(mutex);
            if (!name.empty()) names[shader] = std::string(name);
        }

        const auto* row = rowOf(toHex(*checksum));
        if (!row) row = rainRowOf(name);
        if (!row) return;

        bool isFirst{};
        {
            std::unique_lock lock(mutex);
            auto& first = firsts[indexOf(*row)];
            isFirst = !first;
            if (isFirst) shader->QueryInterface(IID_PPV_ARGS(first.GetAddressOf()));

            rows[shader] = row;
            owners.emplace_back(shader);
            pixelRevision.fetch_add(1, std::memory_order_relaxed);
        }

        if (isFirst) log(std::string("Identified ") + row->name + ".");
    }
    catch (...)
    {
    }
}

void vertexShaderCreated(const void* code, std::size_t size, IUnknown* shader) noexcept
{
    if (!code || !shader) return;

    const auto kind = kindOf(std::string_view(static_cast<const char*>(code), size));
    if (kind == VertexShader::Other) return;

    try
    {
        std::unique_lock lock(mutex);
        vertexShaders[shader] = kind;
        owners.emplace_back(shader);
        vertexRevision.fetch_add(1, std::memory_order_relaxed);
    }
    catch (...)
    {
    }
}

std::string pixelShaderNameOf(IUnknown* shader)
{
    if (!shader) return {};

    const std::shared_lock lock(mutex);
    const auto found = names.find(shader);
    return found != names.end() ? found->second : std::string{};
}

VertexShader vertexShaderOf(IUnknown* shader) noexcept
{
    if (!shader) return VertexShader::Other;

    const auto current = vertexRevision.load(std::memory_order_relaxed);
    if (lastVertexLookup.revision == current && lastVertexLookup.pipeline == shader) return lastVertexLookup.kind;

    std::shared_lock lock(mutex);
    const auto found = vertexShaders.find(shader);
    const auto kind = found != vertexShaders.end() ? found->second : VertexShader::Other;
    lastVertexLookup = {current, shader, kind};

    return kind;
}

void pixelShaderBound(ID3D11DeviceContext* context, IUnknown* shader) noexcept
{
    if (!context) return;

    const auto current = pixelRevision.load(std::memory_order_relaxed);
    const GameShader* row{};
    if (shader)
    {
        if (lastPixelLookup.revision == current && lastPixelLookup.shader == shader)
        {
            row = lastPixelLookup.row;
        }
        else
        {
            std::shared_lock lock(mutex);
            const auto found = rows.find(shader);
            row = found != rows.end() ? found->second : nullptr;
            lastPixelLookup = {current, shader, row};
        }
    }

    boundPixel = {current, context, static_cast<ID3D11PixelShader*>(shader), row, true};
}

void pixelShaderContextFinished(ID3D11DeviceContext* context) noexcept
{
    if (boundPixel.context == context) boundPixel = {};
}

void inputLayoutCreated(IUnknown* layout, DXGI_FORMAT positionFormat) noexcept
{
    if (!layout || positionFormat == DXGI_FORMAT_UNKNOWN) return;

    try
    {
        std::unique_lock lock(mutex);
        positionFormats[layout] = positionFormat;
        owners.emplace_back(layout);
    }
    catch (...)
    {
    }
}

DXGI_FORMAT positionFormatOf(IUnknown* layout) noexcept
{
    if (!layout) return DXGI_FORMAT_UNKNOWN;

    std::shared_lock lock(mutex);
    const auto found = positionFormats.find(layout);

    return found != positionFormats.end() ? found->second : DXGI_FORMAT_UNKNOWN;
}

ID3D11PixelShader* firstCreated(const GameShader& row) noexcept
{
    std::shared_lock lock(mutex);
    return firsts[indexOf(row)].Get();
}

void forget() noexcept
{
    vertexRevision.fetch_add(1, std::memory_order_relaxed);
    pixelRevision.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock(mutex);
    rows.clear();
    vertexShaders.clear();
    positionFormats.clear();
    names.clear();
    for (auto& first : firsts) first.Reset();
    owners.clear();
}

const GameShader* DrawnShader::row() noexcept
{
    lookUp();
    return found;
}

ID3D11PixelShader* DrawnShader::object() noexcept
{
    lookUp();
    if (!shader && rawShader)
    {
        rawShader->AddRef();
        shader.Attach(rawShader);
        rawShader = nullptr;
    }

    return shader.Get();
}

void DrawnShader::lookUp() noexcept
{
    if (isLookedUp) return;

    isLookedUp = true;
    const auto current = pixelRevision.load(std::memory_order_relaxed);
    if (boundPixel.revision == current && boundPixel.context == context && boundPixel.known)
    {
        rawShader = boundPixel.shader;
        found = boundPixel.row;
        return;
    }

    context->PSGetShader(shader.GetAddressOf(), nullptr, nullptr);
    if (!shader) return;

    std::shared_lock lock(mutex);
    if (const auto known = rows.find(shader.Get()); known != rows.end()) found = known->second;
}
}
