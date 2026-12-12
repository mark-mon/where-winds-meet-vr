/* vrkit GPU guard: ID3D12Device vtable slot numbers taken from the SDK's own C declarations (never hand-counted). */
#define CINTERFACE
#define COBJMACROS
#include <stddef.h>
#include <d3d12.h>
#define SLOT(T, M) (int)(offsetof(T##Vtbl, M) / sizeof(void*))
const int vrkit_gg_CreateDescriptorHeap = SLOT(ID3D12Device, CreateDescriptorHeap);
const int vrkit_gg_CreateCommittedResource = SLOT(ID3D12Device, CreateCommittedResource);
const int vrkit_gg_CreateHeap = SLOT(ID3D12Device, CreateHeap);
const int vrkit_gg_CreatePlacedResource = SLOT(ID3D12Device, CreatePlacedResource);
const int vrkit_gg_CreateReservedResource = SLOT(ID3D12Device, CreateReservedResource);
const int vrkit_gg_CreateCommittedResource1 = SLOT(ID3D12Device4, CreateCommittedResource1);
const int vrkit_gg_CreateHeap1 = SLOT(ID3D12Device4, CreateHeap1);
const int vrkit_gg_CreateReservedResource1 = SLOT(ID3D12Device4, CreateReservedResource1);
const int vrkit_gg_CreateCommittedResource2 = SLOT(ID3D12Device8, CreateCommittedResource2);
const int vrkit_gg_CreatePlacedResource1 = SLOT(ID3D12Device8, CreatePlacedResource1);
const int vrkit_gg_CreateCommittedResource3 = SLOT(ID3D12Device10, CreateCommittedResource3);
const int vrkit_gg_CreatePlacedResource2 = SLOT(ID3D12Device10, CreatePlacedResource2);
const int vrkit_gg_CreateReservedResource2 = SLOT(ID3D12Device10, CreateReservedResource2);
