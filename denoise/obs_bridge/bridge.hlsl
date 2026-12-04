cbuffer Dimensions : register(b0) { uint Width; uint Height; uint Pixels; uint Reserved; };
Texture2D<float> Packed : register(t0);
StructuredBuffer<uint> Filtered : register(t1);
RWStructuredBuffer<uint> Unpacked : register(u0);
RWTexture2D<float> PlaneY : register(u1);
RWTexture2D<float> PlaneU : register(u2);
RWTexture2D<float> PlaneV : register(u3);

[numthreads(256,1,1)]
void Unpack(uint3 thread : SV_DispatchThreadID) {
    uint i=thread.x;if(i>=Pixels)return;
    uint x=i%Width,y=i/Width;
    Unpacked[i]=(uint)(saturate(Packed.Load(int3(x*3u,y,0)))*65535.0+0.5);
    Unpacked[Pixels+i]=(uint)(saturate(Packed.Load(int3(x*3u+1u,y,0)))*65535.0+0.5);
    Unpacked[2u*Pixels+i]=(uint)(saturate(Packed.Load(int3(x*3u+2u,y,0)))*65535.0+0.5);
}

[numthreads(256,1,1)]
void ToPlanes(uint3 thread : SV_DispatchThreadID) {
    uint i=thread.x;if(i>=Pixels)return;
    uint2 xy=uint2(i%Width,i/Width);
    PlaneY[xy]=(float)(Filtered[i]&65535u)/65535.0;
    PlaneU[xy]=(float)(Filtered[Pixels+i]&65535u)/65535.0;
    PlaneV[xy]=(float)(Filtered[2u*Pixels+i]&65535u)/65535.0;
}
