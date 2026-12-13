#ifndef HW_I386_VMPORT_VMVGA_H
#define HW_I386_VMPORT_VMVGA_H

typedef bool VMPortSVGACapabilityFunc(void *opaque, uint32_t type,
                                      uint32_t *value);
typedef bool VMPortSVGADebugFunc(void *opaque);

bool vmport_register_svga_capability_provider(
    VMPortSVGACapabilityFunc *func, void *opaque);

/*
 * GuestRPC 的诊断日志开关由 VMVGA 直接提供。不要在 vCPU 线程上用
 * object_resolve_path_type("", "vmvga", ...) 递归遍历 QOM 树：那条路径
 * 会在 Win7/VMware Tools 发来第一条 RPC 时崩溃。
 */
bool vmport_register_svga_debug_provider(
    VMPortSVGADebugFunc *func, void *opaque);

#endif
