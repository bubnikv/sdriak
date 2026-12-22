#pragma once
#include <string>

namespace backend {
    int init(std::string resDir = "");
    float getContentScale();
    void setUserScaleFactor(float factor);
    void beginFrame();
    void render(bool vsync = true);
    void getMouseScreenPos(double& x, double& y);
    void setMouseScreenPos(double x, double y);
    int renderLoop();
    int end();

    // Asks the platform to show url in the default web browser. May block for
    // a moment; call it through weblink::open(), which checks the URL and
    // runs this on a worker thread. False when no browser could be started.
    bool openUrl(const std::string& url);
}