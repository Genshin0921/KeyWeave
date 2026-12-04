cbuffer Dimensions : register(b0) { uint Width; uint Height; uint Count; uint TableLength; };
StructuredBuffer<uint> Source : register(t0);
StructuredBuffer<int> Coefficients : register(t1);
StructuredBuffer<uint> Previous : register(t2);
RWStructuredBuffer<uint> Destination : register(u0);
RWStructuredBuffer<uint> ErrorFlags : register(u1);

bool lookup(uint table, uint previous, uint current, out uint correction) {
    // asint preserves the signed IMAD.WIDE LUT-index interpretation.
    int index=asint(previous-current+65536u);
    if(index<0 || index>=int(TableLength)) {correction=0;return false;}
    correction=asuint(Coefficients[table*TableLength+uint(index)]);
    return true;
}

[numthreads(256,1,1)]
void XPass(uint3 tid : SV_DispatchThreadID) {
    uint thread=tid.x;
    if(thread>=3u*Height)return;
    uint plane=thread/Height, row=thread-plane*Height;
    uint table=plane==0u ? 0u : 2u;
    uint offset=thread*Width;
    uint state=Source[offset]&65535u;
    // Only stored first sample changes; the X recursive state does not.
    uint first=state+(row==0u ? asuint(Coefficients[table*TableLength]) : 0u);
    Destination[offset]=first&65535u;
    for(uint x=1u;x<Width;++x) {
        uint sample=Source[offset+x]&65535u, correction;
        if(!lookup(table,state,sample,correction)) {InterlockedOr(ErrorFlags[0],1u);return;}
        state=sample+correction;
        Destination[offset+x]=state&65535u;
    }
}

[numthreads(256,1,1)]
void YZPass(uint3 tid : SV_DispatchThreadID) {
    uint thread=tid.x;
    if(thread>=3u*Width)return;
    uint plane=thread/Width, x=thread-plane*Width;
    uint spatial=plane==0u ? 0u : 2u, temporal=spatial+1u;
    uint offset=plane*Width*Height;
    uint running=Source[offset+x]&65535u;
    // Unlike X, the first-column sentinel modifies Y's running state.
    if(x==0u)running+=asuint(Coefficients[spatial*TableLength]);
    for(uint y=0u;y<Height;++y) {
        uint pixel=offset+y*Width+x, correction;
        if(y!=0u) {
            uint sample=Source[pixel]&65535u;
            if(!lookup(spatial,running,sample,correction)) {InterlockedOr(ErrorFlags[0],2u);return;}
            running=sample+correction;
        }
        if(!lookup(temporal,Previous[pixel]&65535u,running,correction)) {InterlockedOr(ErrorFlags[0],4u);return;}
        // Destination is both this frame's output and next frame's previous state.
        Destination[pixel]=(running+correction)&65535u;
    }
}
