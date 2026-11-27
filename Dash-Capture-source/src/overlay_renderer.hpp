#pragma once

#include "overlay.hpp"
#include <d3d11.h>
#include <optional>
#include <winrt/base.h>

namespace dash {

class OverlayRenderer {
    struct Sprite {
        int width = 0;
        int height = 0;
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::com_ptr<ID3D11ShaderResourceView> view;
    };

    ID3D11Device* device_;
    ID3D11DeviceContext* context_;
    int width_;
    int height_;
    OverlayTile cameraTile_;
    OverlayTile heartTile_;
    WebcamStyle webcamStyle_;
    HeartStyle heartStyle_;
    winrt::com_ptr<ID3D11VertexShader> vertex_;
    winrt::com_ptr<ID3D11PixelShader> opaque_;
    winrt::com_ptr<ID3D11PixelShader> webcam_;
    winrt::com_ptr<ID3D11PixelShader> text_;
    winrt::com_ptr<ID3D11PixelShader> pointer_;
    winrt::com_ptr<ID3D11SamplerState> sampler_;
    winrt::com_ptr<ID3D11BlendState> blend_;
    winrt::com_ptr<ID3D11Buffer> webcamParams_;
    D3D11_VIEWPORT cameraArea_{};
    Sprite camera_, badge_, cursor_;
    std::shared_ptr<OverlayBitmap const> previousCamera_;
    int bpm_ = 0;
    std::optional<POINT> cursorPoint_;

    void upload(Sprite& sprite, OverlayBitmap const& picture);
    void resizeWebcam(int width, int height);
    void drawSprite(Sprite const& sprite, D3D11_VIEWPORT const& area, ID3D11PixelShader* pixel) const;

public:
    OverlayRenderer(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height,
        OverlayOptions const& options, bool cursor);
    bool prepare(std::shared_ptr<OverlayBitmap const> picture, int bpm, std::optional<POINT> cursor);
    void draw(ID3D11RenderTargetView* target) const;
};

}
