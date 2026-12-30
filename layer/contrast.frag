#version 450
#ifdef LOCAL_READ
layout(input_attachment_index=0,binding=2) uniform subpassInput frame;
#else
layout(binding=0) uniform sampler2D frame;
#endif
layout(push_constant) uniform Params {
    ivec2 size; int linear; float scale; float encodedGain; float kneeCode;
} u;
layout(location=0) out vec4 color;

void main() {
#ifdef LOCAL_READ
    color = subpassLoad(frame);
#else
    color = texelFetch(frame, ivec2(gl_FragCoord.xy), 0);
#endif
    vec3 c = color.rgb;
    float p = max(c.r, max(c.g,c.b));
    float s = u.scale;
    // Keep absolute luminance up to 75% of available peak. Roll off highlights
    // smoothly to the remaining headroom using a shared gain for all channels.
    float k = 0.75*s;
    float gain = 1./s;
    float factor = u.encodedGain;
    if (p > (u.linear != 0 ? k : u.kneeCode)) {
        float m = u.linear != 0 ? p : pow((p+.055)/1.055, 2.4);
        float x = m-k;
        float peak = k + x/(1. + x*(1.-s)/((s-k)*(1.-k)));
        gain = peak/(s*m);
        factor = pow(gain, 1./2.4);
    }
    if (u.linear != 0) {
        color.rgb = c * gain;
    } else {
        // UNORM stores sRGB codes. Within either segment we can combine
        // decode, linear gain and encode. At high gains dark colours can
        // cross the toe, where interpolation would distort shadow detail.
        vec3 toe = c * gain;
        vec3 high = (c + .055) * factor - .055;
        bvec3 lowInput = lessThanEqual(c, vec3(.04045));
        bvec3 lowOutput = lessThanEqual(toe, vec3(12.92 * .0031308));
        if (any(notEqual(lowInput, lowOutput))) {
            vec3 encoded = 1.055 * pow(toe / 12.92, vec3(1./2.4)) - .055;
            toe = mix(encoded, toe, lowOutput);
        }
        color.rgb = mix(high, toe, lowInput);
    }
}
