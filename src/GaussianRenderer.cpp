#include "GaussianRenderer.h"
#include <maya/MGlobal.h>
#include <iostream>
#include <fstream>
#include <sstream>
#include <numeric>
#include <algorithm>
#include <mutex>
#include <cstring>

std::string GaussianRenderer::s_shaderDir;

GaussianRenderer::GaussianRenderer() {}

GaussianRenderer::~GaussianRenderer() {
    destroyGL();
}

void GaussianRenderer::initGL() {
    if (vao_ != 0) return;

    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);

    glGenBuffers(1, &posBuf_);
    glGenBuffers(1, &rotBuf_);
    glGenBuffers(1, &sclBuf_);
    glGenBuffers(1, &shBuf_);
    glGenBuffers(1, &shRestBuf_);
    glGenBuffers(1, &indexBuf_);
    glGenBuffers(1, &keyBuf_);

    buildShaderProgram();
    buildSortProgram();
    glBindVertexArray(0);
}

void GaussianRenderer::destroyGL() {
    if (vao_) glDeleteVertexArrays(1, &vao_);
    if (posBuf_) glDeleteBuffers(1, &posBuf_);
    if (rotBuf_) glDeleteBuffers(1, &rotBuf_);
    if (sclBuf_) glDeleteBuffers(1, &sclBuf_);
    if (shBuf_) glDeleteBuffers(1, &shBuf_);
    if (shRestBuf_) glDeleteBuffers(1, &shRestBuf_);
    if (indexBuf_) glDeleteBuffers(1, &indexBuf_);
    if (keyBuf_) glDeleteBuffers(1, &keyBuf_);
    if (drawProgram_) glDeleteProgram(drawProgram_);
    if (sortProgram_) glDeleteProgram(sortProgram_);
    if (depthProgram_) glDeleteProgram(depthProgram_);
    vao_ = 0;
}

void GaussianRenderer::uploadSplats(const SplatData& data) {
    initGL();
    splatCount_         = data.splatCount;
    loadedShDegree_     = (data.shDegree >= 1 && !data.sh_rest.empty()) ? data.shDegree : 0;
    restFloatsPerSplat_ = (loadedShDegree_ >= 1) ? data.restFloatsPerSplat : 0;
    sortDirty_          = true; // force re-sort after new data
    if (splatCount_ == 0) {
        // Release the GPU memory of the previous splats
        for (GLuint buf : { posBuf_, rotBuf_, sclBuf_, shBuf_, shRestBuf_, indexBuf_, keyBuf_ }) {
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
            glBufferData(GL_SHADER_STORAGE_BUFFER, 0, nullptr, GL_STATIC_DRAW);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        return;
    }

    // Compute next power-of-2 for bitonic sort — the sort must operate on n entries
    // where n >= splatCount_, otherwise out-of-bounds writes corrupt GPU memory.
    sortN_ = 1;
    while (sortN_ < (uint32_t)splatCount_) sortN_ <<= 1;

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, posBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, data.positions.size() * sizeof(float), data.positions.data(), GL_STATIC_DRAW);

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, rotBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, data.rotations.size() * sizeof(float), data.rotations.data(), GL_STATIC_DRAW);

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sclBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, data.scales.size() * sizeof(float), data.scales.data(), GL_STATIC_DRAW);

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, shBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, data.sh_dc.size() * sizeof(float), data.sh_dc.data(), GL_STATIC_DRAW);

    // SH rest buffer (binding 6): restFloatsPerSplat_ floats per splat (9/24/45).
    // Upload a single zero float when SH rest is absent so the buffer object is valid.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, shRestBuf_);
    if (loadedShDegree_ >= 1) {
        glBufferData(GL_SHADER_STORAGE_BUFFER, data.sh_rest.size() * sizeof(float),
                     data.sh_rest.data(), GL_STATIC_DRAW);
    } else {
        float zero = 0.0f;
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(float), &zero, GL_STATIC_DRAW);
    }

    // IndexBuffer: size = sortN_. Valid entries [0..splatCount_-1] = identity order.
    // Padding entries [splatCount_..sortN_-1] = index 0 (safe dummy, never drawn).
    std::vector<uint32_t> indices(sortN_, 0);
    std::iota(indices.begin(), indices.begin() + splatCount_, 0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, indexBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sortN_ * sizeof(uint32_t), indices.data(), GL_DYNAMIC_DRAW);

    // KeyBuffer (depths): size = sortN_. Fill ALL entries with +INF so padding sorts to end.
    const float kInf = std::numeric_limits<float>::infinity();
    std::vector<float> depths(sortN_, kInf);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, keyBuf_);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sortN_ * sizeof(float), depths.data(), GL_DYNAMIC_DRAW);

    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    MGlobal::displayInfo(MString("[GaussianSplat] Uploaded ") + splatCount_ + " splats (sortN=" + (int)sortN_ + ").");
}

void GaussianRenderer::sort(const MMatrix& wvm) {
    if (splatCount_ == 0) return;

    // Build float matrix and check whether the camera moved since last sort.
    float f_wvm[16];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) f_wvm[i*4+j] = (float)wvm[i][j];

    if (!sortDirty_) {
        bool changed = false;
        for (int k = 0; k < 16 && !changed; ++k)
            if (std::abs(f_wvm[k] - prevWVM_[k]) > 1e-6f) changed = true;
        if (!changed) return;
    }
    sortDirty_ = false;
    std::memcpy(prevWVM_, f_wvm, sizeof(f_wvm));

    // 1. Calculate Depths
    glUseProgram(depthProgram_);
    glUniformMatrix4fv(depthUniforms_.wvm,       1, GL_FALSE, f_wvm);
    glUniform1ui(      depthUniforms_.numSplats,  splatCount_);

    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, posBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, keyBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, indexBuf_);

    uint32_t numGroups = (splatCount_ + 255) / 256;
    glDispatchCompute(numGroups, 1, 1);
    glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);

    // 2. GPU Bitonic Sort — iterative multi-pass over sortN_ entries
    if (!sortProgram_) return;

    glUseProgram(sortProgram_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, keyBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, indexBuf_);
    glUniform1ui(sortUniforms_.numSplats, sortN_);

    uint32_t sortGroups = (sortN_ + 255) / 256;

    for (uint32_t p = 1; p < sortN_; p <<= 1) {
        for (uint32_t q = p; q >= 1; q >>= 1) {
            glUniform1ui(sortUniforms_.p, p);
            glUniform1ui(sortUniforms_.q, q);
            glDispatchCompute(sortGroups, 1, 1);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
    }
}

void GaussianRenderer::draw(const MHWRender::MDrawContext& ctx, float splatScale, float opacityMult, int shDegree, bool sRGBToLinear, float gamma) {
    static std::once_flag glewOnce;
    std::call_once(glewOnce, []() {
        glewExperimental = GL_TRUE;
        GLenum err = glewInit();
        if (err != GLEW_OK)
            MGlobal::displayWarning(MString("[GaussianSplat] GLEW init: ") + (const char*)glewGetErrorString(err));
        else
            MGlobal::displayInfo("[GaussianSplat] GLEW initialized.");
    });

    // Swap-and-release: move pendingData_ out under the lock (microseconds),
    // then upload outside the critical section so setPendingData() never blocks
    // on a multi-hundred-ms glBufferData transfer.
    SplatData uploadData;
    bool shouldUpload = false;
    {
        std::lock_guard<std::mutex> lock(dataMutex_);
        if (newDataAvailable_) {
            uploadData = std::move(pendingData_);
            pendingData_ = SplatData();
            newDataAvailable_ = false;
            shouldUpload = true;
        }
    }
    if (shouldUpload) {
        uploadSplats(uploadData);
    }

    if (!isReady()) return;

    if (drawProgram_ == 0) {
        MGlobal::displayError("[GaussianSplat] drawProgram_ is 0 — shaders failed to compile!");
        return;
    }

    MMatrix wvm = ctx.getMatrix(MHWRender::MFrameContext::kWorldViewMtx);
    MMatrix pm  = ctx.getMatrix(MHWRender::MFrameContext::kProjectionMtx);

    sort(wvm);

    // Object-space camera position. Must be computed here: the MFrameContext in
    // prepareForDraw cannot supply matrices that depend on the object transform.
    MMatrix iwvm = wvm.inverse();
    float camPos[3] = { (float)iwvm[3][0], (float)iwvm[3][1], (float)iwvm[3][2] };

    float f_wvm[16], f_pm[16];
    for(int i=0; i<4; ++i) for(int j=0; j<4; ++j) {
        f_wvm[i*4+j] = (float)wvm[i][j];
        f_pm[i*4+j]  = (float)pm[i][j];
    }

    int x, y, w, h; ctx.getViewportDimensions(x, y, w, h);
    int viewport[4] = {x, y, w, h};

    glUseProgram(drawProgram_);
    // GL_FALSE: treat f_wvm as column-major. Since f_wvm is stored row-major (Maya convention),
    // GLSL receives the transpose of Maya's matrix, which is exactly what OpenGL column-vector
    // math needs: GLSL_mat = Maya_mat^T, so (GLSL_mat * col_vec) == (row_vec * Maya_mat).
    glUniformMatrix4fv(drawUniforms_.wvm,        1, GL_FALSE, f_wvm);
    glUniformMatrix4fv(drawUniforms_.pm,          1, GL_FALSE, f_pm);
    glUniform1f(       drawUniforms_.splatScale,  splatScale);
    glUniform1f(       drawUniforms_.opacityMult, opacityMult);
    glUniform4iv(      drawUniforms_.viewport,    1, viewport);
    // Cap requested degree by what's actually loaded on the GPU.
    int effectiveDegree = std::min(shDegree, loadedShDegree_);
    if (effectiveDegree < 0) effectiveDegree = 0;
    glUniform1i(       drawUniforms_.shDegree,           effectiveDegree);
    glUniform1i(       drawUniforms_.restFloatsPerSplat, restFloatsPerSplat_);
    glUniform1i(       drawUniforms_.sRGBToLinear,       sRGBToLinear ? 1 : 0);
    glUniform1f(       drawUniforms_.gamma,              gamma);
    glUniform3fv(      drawUniforms_.camPos,             1, camPos);

    glBindVertexArray(vao_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, posBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, rotBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, sclBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, shBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, indexBuf_);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, shRestBuf_);

    glDrawArraysInstanced(GL_TRIANGLES, 0, 6, splatCount_);

    // Check for GL errors after draw
    GLenum glErr = glGetError();
    if (glErr != GL_NO_ERROR) {
        static bool errReported = false;
        if (!errReported) {
            errReported = true;
            MGlobal::displayError(MString("[GaussianSplat] GL error after draw: ") + (int)glErr);
        }
    }

    glBindVertexArray(0);
    glUseProgram(0);
}

GLuint GaussianRenderer::loadShader(GLenum type, const char* path) {
    std::ifstream file(path);
    if (!file) {
        MGlobal::displayError(MString("[GaussianSplat] Cannot open shader: ") + path);
        return 0;
    }
    std::stringstream ss; ss << file.rdbuf();
    std::string src = ss.str();
    const char* srcPtr = src.c_str();
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &srcPtr, nullptr);
    glCompileShader(s);

    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        std::string log(len > 0 ? len : 1, '\0');
        glGetShaderInfoLog(s, len, nullptr, &log[0]);
        MGlobal::displayError(MString("[GaussianSplat] Shader compile error (") + path + "):\n" + log.c_str());
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint GaussianRenderer::linkProgram(GLuint vert, GLuint frag, GLuint comp) {
    GLuint p = glCreateProgram();
    if (vert) glAttachShader(p, vert);
    if (frag) glAttachShader(p, frag);
    if (comp) glAttachShader(p, comp);
    glLinkProgram(p);

    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string log(len > 0 ? len : 1, '\0');
        glGetProgramInfoLog(p, len, nullptr, &log[0]);
        MGlobal::displayError(MString("[GaussianSplat] Program link error:\n") + log.c_str());
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

void GaussianRenderer::buildShaderProgram() {
    std::string vPath = s_shaderDir + "gaussian.vert";
    std::string fPath = s_shaderDir + "gaussian.frag";
    GLuint v = loadShader(GL_VERTEX_SHADER, vPath.c_str());
    GLuint f = loadShader(GL_FRAGMENT_SHADER, fPath.c_str());
    if (v && f) {
        if (drawProgram_) glDeleteProgram(drawProgram_); // H1: release old program
        drawProgram_ = linkProgram(v, f);
        if (drawProgram_) {
            // M1: cache uniform locations once after linking
            drawUniforms_.wvm        = glGetUniformLocation(drawProgram_, "u_wvm");
            drawUniforms_.pm         = glGetUniformLocation(drawProgram_, "u_pm");
            drawUniforms_.splatScale = glGetUniformLocation(drawProgram_, "u_splatScale");
            drawUniforms_.opacityMult= glGetUniformLocation(drawProgram_, "u_opacityMult");
            drawUniforms_.viewport           = glGetUniformLocation(drawProgram_, "u_viewport");
            drawUniforms_.shDegree           = glGetUniformLocation(drawProgram_, "u_shDegree");
            drawUniforms_.restFloatsPerSplat = glGetUniformLocation(drawProgram_, "u_restFloatsPerSplat");
            drawUniforms_.sRGBToLinear       = glGetUniformLocation(drawProgram_, "u_sRGBToLinear");
            drawUniforms_.gamma              = glGetUniformLocation(drawProgram_, "u_gamma");
            drawUniforms_.camPos             = glGetUniformLocation(drawProgram_, "u_camPos");
        }
    }
    if (v) glDeleteShader(v);
    if (f) glDeleteShader(f);
}

void GaussianRenderer::buildSortProgram() {
    std::string dPath = s_shaderDir + "depth.comp";
    std::string sPath = s_shaderDir + "sort.comp";
    GLuint d = loadShader(GL_COMPUTE_SHADER, dPath.c_str());
    if (d) {
        if (depthProgram_) glDeleteProgram(depthProgram_); // H1
        depthProgram_ = linkProgram(0, 0, d);
        if (depthProgram_) {
            depthUniforms_.wvm      = glGetUniformLocation(depthProgram_, "u_wvm");
            depthUniforms_.numSplats= glGetUniformLocation(depthProgram_, "u_numSplats");
        }
    }
    GLuint s = loadShader(GL_COMPUTE_SHADER, sPath.c_str());
    if (s) {
        if (sortProgram_) glDeleteProgram(sortProgram_); // H1
        sortProgram_ = linkProgram(0, 0, s);
        if (sortProgram_) {
            sortUniforms_.numSplats = glGetUniformLocation(sortProgram_, "u_numSplats");
            sortUniforms_.p         = glGetUniformLocation(sortProgram_, "u_p");
            sortUniforms_.q         = glGetUniformLocation(sortProgram_, "u_q");
        }
    }
    if (d) glDeleteShader(d);
    if (s) glDeleteShader(s);
}
