#version 450

// Input from vertex shader
layout(location = 0) in vec3 fragColor;
layout(location = 1) in vec3 fragNormal;
layout(location = 2) in vec3 fragWorldPos;
layout(location = 3) in flat vec4 fragHighlightColor;

// Per-frame uniforms (set 0, binding 0)
layout(set = 0, binding = 0) uniform FrameUBO {
    mat4 view;
    mat4 proj;
    vec4 cameraPosTime; // xyz = camera world position, w = elapsed time
} ubo;

// Output (linear HDR->LDR color; B8G8R8A8_SRGB swapchain applies hardware sRGB OETF)
layout(location = 0) out vec4 outColor;

const float PI = 3.14159265359;
const float DEFAULT_METALLIC = 0.25;
const float DEFAULT_ROUGHNESS = 0.35;

const vec3 LIGHT_DIRECTIONS[3] = vec3[3](
    normalize(vec3(1.0, 1.2, 0.8)),   // Key light
    normalize(vec3(-1.0, 0.5, 0.6)),  // Cool fill light
    normalize(vec3(0.0, -0.6, -1.0))  // Back rim light
);

const vec3 LIGHT_COLORS[3] = vec3[3](
    vec3(2.4, 2.35, 2.25),            // Warm key radiance
    vec3(0.7, 0.85, 1.1),             // Cool fill radiance
    vec3(0.5, 0.65, 0.9)              // Subtle rim radiance
);

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    float x = clamp(1.0 - cosTheta, 0.0, 1.0);
    float x2 = x * x;
    float x5 = x2 * x2 * x;
    return F0 + (1.0 - F0) * x5;
}

float distributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / max(PI * denom * denom, 1e-6);
}

float geometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / max(NdotV * (1.0 - k) + k, 1e-6);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    return geometrySchlickGGX(NdotV, roughness) * geometrySchlickGGX(NdotL, roughness);
}

vec3 tonemapACES(vec3 x) {
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);
}

vec3 safeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-12) ? (v * inversesqrt(len2)) : fallback;
}

void main() {
    vec3 N = safeNormalize(fragNormal, vec3(0.0, 1.0, 0.0));
    vec3 V = safeNormalize(ubo.cameraPosTime.xyz - fragWorldPos, vec3(0.0, 0.0, 1.0));
    float NdotV = max(dot(N, V), 0.0);

    vec3 albedo = max(fragColor, vec3(0.0));
    float metallic = DEFAULT_METALLIC;
    float roughness = clamp(DEFAULT_ROUGHNESS, 0.04, 1.0);

    vec3 F0 = mix(vec3(0.04), albedo, metallic);

    vec3 Lo = vec3(0.0);
    for (int i = 0; i < 3; ++i) {
        vec3 L = LIGHT_DIRECTIONS[i];
        vec3 H = safeNormalize(V + L, N);
        float NdotL = max(dot(N, L), 0.0);
        if (NdotL <= 0.0) {
            continue;
        }

        float D = distributionGGX(N, H, roughness);
        float G = geometrySmith(N, V, L, roughness);
        vec3 F = fresnelSchlick(max(dot(H, V), 0.0), F0);

        vec3 specular = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
        vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
        vec3 diffuse = kD * albedo / PI;

        Lo += (diffuse + specular) * LIGHT_COLORS[i] * NdotL;
    }

    // Hemisphere ambient + Fresnel grazing reflection in linear space
    vec3 viewFresnel = fresnelSchlick(NdotV, F0);
    vec3 skyColor = vec3(0.14, 0.18, 0.25);
    vec3 groundColor = vec3(0.05, 0.05, 0.06);
    vec3 hemi = mix(groundColor, skyColor, N.y * 0.5 + 0.5);
    vec3 ambient = hemi * albedo * (1.0 - metallic) + hemi * viewFresnel * 0.6;

    vec3 linearColor = tonemapACES(ambient + Lo);

    // Optional wireframe / legacy viewport selection highlight (rgb = linear sRGB color, a = weight)
    float hlAlpha = clamp(fragHighlightColor.a, 0.0, 1.0);
    if (hlAlpha > 0.001) {
        linearColor = mix(linearColor, fragHighlightColor.rgb, hlAlpha);
    }

    // Output linear color directly — NO manual pow(1/2.2) (swapchain is B8G8R8A8_SRGB)
    outColor = vec4(linearColor, 1.0);
}
