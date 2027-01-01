/* ============================================================================
 * MyIntelGPUMTLDriver.mm -- 6.0.0 MODULAR COMPOSITION ROOT (unity TU)
 *
 * The 7,557-line 5.0.471 monolith was decomposed into focused modules under
 * src/{Core,Bridge,Device,Surface,Queue,Shader,State}. Each fragment is kept
 * < 600 lines and is #import-ed here in exact dependency order, so the Metal
 * SPI class cluster and its file-private ABI helper graph compile as one TU
 * with zero behavior drift. The C/parser/ring runtimes remain separate TUs
 * (myintel_rcs3d.c, myintel_mtlb_parser.mm, myintel_xgdr_cycle.mm,
 *  wtl_runtime.c). Build via the top-level Makefile (or build.sh).
 * ==========================================================================*/

#import "Core/ProcessGuard.mm"
#import "Surface/TextureBuffer.mm"
#import "Device/DeviceInternal.mm"
#import "Queue/BlitCopyOp.mm"
#import "Bridge/AccelClient.mm"
#import "Surface/IOSurfaceBridge.mm"
#import "Surface/Texture.mm"
#import "Surface/TexturePixelOps.mm"
#import "Queue/BlitEncoder.mm"
#import "Queue/EncoderBase.mm"
#import "Queue/RenderEncoder.mm"
#import "Queue/RenderDraw3D_p1.mm"
#import "Queue/RenderDraw3D_p2.mm"
#import "Queue/RenderEncoderTail.mm"
#import "Queue/ComputeEncoder.mm"
#import "Queue/CommandBufferExtras.mm"
#import "Queue/CommandBuffer.mm"
#import "Queue/CommandBufferCommit.mm"
#import "Queue/CommandBufferCompletion.mm"
#import "Queue/CommandStack.mm"
#import "State/Fence.mm"
#import "Shader/Function.mm"
#import "Shader/MesaPackBridge.mm"
#import "Shader/RenderPipelineState.mm"
#import "Shader/ComputePipelineState.mm"
#import "State/DepthStencilState.mm"
#import "State/SamplerState.mm"
#import "Device/DeviceLifecycle.mm"
#import "Device/IGAccelDevice.mm"
#import "Bridge/GemAllocator.mm"
#import "Bridge/Rcs3DSubmit.mm"
#import "Device/DeviceFactory.mm"
#import "Device/MTLIGAccelDevice.mm"
