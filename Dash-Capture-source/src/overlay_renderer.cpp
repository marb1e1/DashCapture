#include "overlay_renderer.hpp"
#include <algorithm>
#include <d3dcompiler.h>

namespace dash {
namespace {

constexpr char shader[] = R"(
struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Vertex vertex(uint index : SV_VertexID) {
    Vertex output;
    output.uv = float2((index << 1) & 2, index & 2);
    output.position = float4(output.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return output;
}
Texture2D image : register(t0);
SamplerState smoothSampler : register(s0);
float4 opaque(Vertex input) : SV_Target {
    return float4(image.Sample(smoothSampler, input.uv).rgb, 1);
}
float4 text(Vertex input) : SV_Target {
    return image.Sample(smoothSampler, input.uv);
}
cbuffer WebcamStyle : register(b0) {
    float2 dimensions;
    float stroke;
    float radius;
    float4 strokeColor;
};
float4 webcam(Vertex input) : SV_Target {
    float2 delta = abs((input.uv - 0.5) * dimensions) - dimensions * 0.5 + radius;
    float distance = length(max(delta, 0)) + min(max(delta.x, delta.y), 0) - radius;
    float mask = saturate(0.5 - distance);
    float border = stroke > 0 ? saturate(0.5 + distance + stroke) : 0;
    return float4(lerp(image.Sample(smoothSampler, input.uv).rgb, strokeColor.rgb, border), mask);
}
float4 pointer(Vertex input) : SV_Target {
    float4 pixel = image.Sample(smoothSampler, input.uv);
    clip(pixel.a - 0.5);
    return float4(pixel.rgb, 1);
}
)";

winrt::com_ptr<ID3DBlob> compile(char const* entry, char const* profile) {
    winrt::com_ptr<ID3DBlob> code;
    winrt::check_hresult(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr,
        entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL2, 0, code.put(), nullptr));
    return code;
}

}

OverlayRenderer::OverlayRenderer(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height,
    OverlayOptions const& options, bool cursor)
    : device_(device), context_(context), width_(width), height_(height),
      cameraTile_(options.camera), heartTile_(options.heartRate),
      webcamStyle_(options.webcamStyle), heartStyle_(options.heartStyle) {
    static const auto vs = compile("vertex", "vs_4_0");
    winrt::check_hresult(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, vertex_.put()));
    const bool styledWebcam = cameraTile_.enabled && (webcamStyle_.borderPixels || webcamStyle_.roundingPercent);
    if (cameraTile_.enabled && !styledWebcam) {
        static const auto ps = compile("opaque", "ps_4_0");
        winrt::check_hresult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, opaque_.put()));
    }
    if (styledWebcam) {
        static const auto ps = compile("webcam", "ps_4_0");
        winrt::check_hresult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, webcam_.put()));
        D3D11_BUFFER_DESC params{};
        params.ByteWidth = 8 * sizeof(float);
        params.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        winrt::check_hresult(device->CreateBuffer(&params, nullptr, webcamParams_.put()));
    }
    if (heartTile_.enabled) {
        static const auto ps = compile("text", "ps_4_0");
        winrt::check_hresult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, text_.put()));
    }
    if (styledWebcam || heartTile_.enabled) {
        D3D11_BLEND_DESC blend{};
        auto& output = blend.RenderTarget[0];
        output.BlendEnable = TRUE;
        output.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        output.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        output.BlendOp = D3D11_BLEND_OP_ADD;
        output.SrcBlendAlpha = D3D11_BLEND_ONE;
        output.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        output.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        output.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        winrt::check_hresult(device->CreateBlendState(&blend, blend_.put()));
    }
    if (cursor) {
        static const auto ps = compile("pointer", "ps_4_0");
        winrt::check_hresult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, pointer_.put()));
        upload(cursor_, cursorBitmap());
    }
    D3D11_SAMPLER_DESC desc{};
    desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    winrt::check_hresult(device->CreateSamplerState(&desc, sampler_.put()));
}

void OverlayRenderer::upload(Sprite& sprite, OverlayBitmap const& picture) {
    if (!sprite.texture || sprite.width != picture.width || sprite.height != picture.height) {
        Sprite replacement;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = picture.width;
        desc.Height = picture.height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        winrt::check_hresult(device_->CreateTexture2D(&desc, nullptr, replacement.texture.put()));
        winrt::check_hresult(device_->CreateShaderResourceView(replacement.texture.get(), nullptr, replacement.view.put()));
        replacement.width = picture.width;
        replacement.height = picture.height;
        sprite = std::move(replacement);
    }
    context_->UpdateSubresource(sprite.texture.get(), 0, nullptr, picture.pixels.data(),
        picture.width * sizeof(uint32_t), 0);
}

void OverlayRenderer::resizeWebcam(int width, int height) {
    auto rect = overlayLayout(width_, height_, cameraTile_, width, height);
    cameraArea_ = {rect.x, rect.y, rect.width, rect.height, 0.f, 1.f};
    if (!webcamParams_) return;
    auto color = webcamStyle_.borderRgb;
    const float params[]{rect.width, rect.height, webcamBorderWidth(height_, rect, webcamStyle_),
        webcamRadius(rect, webcamStyle_), ((color >> 16) & 255) / 255.f,
        ((color >> 8) & 255) / 255.f, (color & 255) / 255.f, 1.f};
    context_->UpdateSubresource(webcamParams_.get(), 0, nullptr, params, 0, 0);
}

bool OverlayRenderer::prepare(std::shared_ptr<OverlayBitmap const> picture, int bpm, std::optional<POINT> cursor) {
    cursorPoint_ = cursor_.texture ? cursor : std::nullopt;
    if (cameraTile_.enabled && picture && picture != previousCamera_) {
        if (camera_.width != picture->width || camera_.height != picture->height) resizeWebcam(picture->width, picture->height);
        upload(camera_, *picture);
    }
    previousCamera_ = cameraTile_.enabled ? std::move(picture) : nullptr;
    if (heartTile_.enabled && bpm && bpm != bpm_) upload(badge_, heartRateBadge(bpm, heartStyle_));
    bpm_ = heartTile_.enabled ? bpm : 0;
    return cursorPoint_.has_value() || previousCamera_ || bpm_ != 0;
}

void OverlayRenderer::drawSprite(Sprite const& sprite, D3D11_VIEWPORT const& area, ID3D11PixelShader* pixel) const {
    auto view = sprite.view.get();
    context_->PSSetShaderResources(0, 1, &view);
    context_->PSSetShader(pixel, nullptr, 0);
    context_->RSSetViewports(1, &area);
    context_->Draw(3, 0);
}

void OverlayRenderer::draw(ID3D11RenderTargetView* target) const {
    context_->OMSetRenderTargets(1, &target, nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertex_.get(), nullptr, 0);
    auto sampler = sampler_.get();
    context_->PSSetSamplers(0, 1, &sampler);
    if (previousCamera_) {
        if (webcam_) {
            auto buffer = webcamParams_.get();
            context_->PSSetConstantBuffers(0, 1, &buffer);
            context_->OMSetBlendState(blend_.get(), nullptr, 0xffffffff);
        }
        drawSprite(camera_, cameraArea_, webcam_ ? webcam_.get() : opaque_.get());
        if (webcam_) context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    }
    if (bpm_) {
        auto area = heartRateLayout(width_, height_, heartTile_, badge_.width, badge_.height);
        D3D11_VIEWPORT viewport{area.x, area.y, area.width, area.height, 0.f, 1.f};
        context_->OMSetBlendState(blend_.get(), nullptr, 0xffffffff);
        drawSprite(badge_, viewport, text_.get());
        context_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    }
    if (cursorPoint_) {
        D3D11_VIEWPORT area{static_cast<float>(cursorPoint_->x), static_cast<float>(cursorPoint_->y),
            static_cast<float>(cursor_.width), static_cast<float>(cursor_.height), 0.f, 1.f};
        drawSprite(cursor_, area, pointer_.get());
    }
    ID3D11ShaderResourceView* noTexture = nullptr;
    context_->PSSetShaderResources(0, 1, &noTexture);
    context_->OMSetRenderTargets(0, nullptr, nullptr);
}

}
