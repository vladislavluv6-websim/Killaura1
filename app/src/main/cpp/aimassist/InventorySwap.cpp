#include "InventorySwap.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <cstring>

#include "ClientBridge.hpp"
#include "DiagLog.hpp"
#include "GameEcs.hpp"
#include "Memory.hpp"

namespace aimbot {
namespace {

constexpr uintptr_t kPlayerInventory = 0x590;
constexpr uintptr_t kPlayerInventoryContainer = 0xB8;
constexpr uintptr_t kContainerItems = 0x140;
constexpr size_t kItemStackSize = 0x98;
constexpr size_t kMaxSlots = 36;
constexpr int kOffhandSlotPreferred = 1;
constexpr size_t kSetOffhandSlotVtableIndex = 79;
constexpr size_t kSetItemVtableIndex = 13;
constexpr size_t kItemGetDescriptionIdVtableIndex = 5;

// 1.26.60.4, ARM64. Modern ItemStackRequest path: the client-side request
// builder is owned by ItemStackNetManagerClient. Its vptr is stable inside
// libminecraftpe, so we locate the live builder by pointer scan instead of
// hardcoding another object-graph offset.
constexpr uintptr_t kRequestBuilderVtable = 0x13d21C98;
constexpr uintptr_t kLoopbackPacketSenderVtable = 0x13B3AC00;
constexpr size_t kSendToServerVtableIndex = 5;
constexpr uintptr_t kPlayerActionCtor = 0xDA9CBC4;
constexpr size_t kPlayerActionSize = 0x80;
constexpr uintptr_t kContainerCloseCtor = 0xC761048;
constexpr size_t kContainerCloseSize = 0x68;
constexpr uint8_t kPlayerActionOpenInventory = 6;
constexpr uintptr_t kMakeSwapAction = 0x10134D28;
constexpr uintptr_t kInitRequest = 0x1008E788;
constexpr uintptr_t kAddRequestAction = 0x1008FA6C;
constexpr uintptr_t kTakeRequest = 0x1008E948;
constexpr uintptr_t kFlushRequests = 0x1008F834;
constexpr uintptr_t kItemStackNetId = 0x80;
constexpr uintptr_t kItemStackNetIdValue = 0x88;
constexpr uintptr_t kItemStackNetIdTag = 0x90;
constexpr uint8_t kContainerHotbar = 28;
constexpr uint8_t kContainerInventory = 29;
constexpr uint8_t kContainerOffhand = 34;
constexpr uint8_t kOffhandRequestSlot = 1;

// Legacy InventoryTransaction path. The game already knows how to build and
// stamp the two actions when it owns the ItemStacks; reusing its own setters
// avoids guessing the transaction ABI.
constexpr size_t kPlayerSetItemVtableIndex = 72;
constexpr uintptr_t kItemStackCopyCtor = 0x1076F8F8;

struct ItemStackNetIdVariant {
  uint8_t bytes[0x18];
};

struct ItemStackRequestSlotInfo {
  uint8_t container;       // +0x00 ContainerEnumName
  uint8_t pad0[3];
  uint32_t dynamicId;      // +0x04
  uint8_t hasDynamicId;    // +0x08
  uint8_t pad1[3];
  uint8_t slot;            // +0x0c
  uint8_t pad2[3];
  ItemStackNetIdVariant netId; // +0x10
};
static_assert(sizeof(ItemStackRequestSlotInfo) == 0x28,
              "ItemStackRequestSlotInfo must match 1.26.60 ABI");

using MakeSwapActionFn = void (*)(void **out, const ItemStackRequestSlotInfo *src,
                                  const ItemStackRequestSlotInfo *dst);
using InitRequestFn = void (*)(void *builder, uint8_t clientSide);
using RequestLifecycleFn = void (*)(void *builder);
using AddRequestActionFn = void (*)(void *builder, void **action);

const char *const kTag = "AutoSwap";

using ActorOffhandFn = void (*)(void *, const void *);
using ContainerSetItemFn = void (*)(void *, int, const void *);
using SetPlayerItemFn = void (*)(void *, int, const void *);
using ItemStackCopyFn = void (*)(void *, const void *);

enum class Pending : int { None = 0, On = 1, Off = 2 };
std::atomic<int> g_action{static_cast<int>(Pending::None)};
std::atomic<int> g_lastResult{0};
std::atomic<int> g_status{0};
std::atomic<int> g_originalSlot{-1};
std::atomic<bool> g_armed{false};

// Hidden inventory session. The server only accepts ItemStackRequest while it
// believes a container is open, so the open packet must reach the server
// before the request and the close must wait for the response. Sending
// open -> request -> close in one tick is what makes the server kick.
constexpr int64_t kOpenAckDelayMs = 250;
constexpr int64_t kResponseWaitMs = 700;
constexpr int64_t kSessionTimeoutMs = 5000;

struct HiddenSwapSession {
  bool active = false;
  void *builder = nullptr;
  void *sender = nullptr;
  uintptr_t base = 0;
  int phase = 0; // 1 = open sent, request prepared; 2 = request flushed
  int64_t phaseStart = 0;
  int64_t started = 0;
  int sourceSlot = -1;
  int destSlot = -1;
};

HiddenSwapSession g_hidden;

int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

using ContainerRemoveItemFn = void (*)(void *, int, int);
uintptr_t virtualFunction(void *object, size_t index);
bool isTotem(void *stack);
bool setInventorySlot(void *inventory, int slot, const void *item);
const void *offhandItem(void *player);
int offhandSlotIndex(void *player);

bool clearContainerSlot(void *container, int slot) {
  const uintptr_t fn = virtualFunction(container, 15);
  if (!fn) return false;
  // Container::removeItem(slot, count); 0xFF гарантированно очищает слот.
  reinterpret_cast<ContainerRemoveItemFn>(fn)(container, slot, 0xFF);
  return true;
}

bool clearHandSlot(void *player, int) {
  return clearContainerSlot(gameecs::handItemContainer(player),
                            offhandSlotIndex(player));
}

bool readPointer(uintptr_t address, uintptr_t &value) {
  if (!aimbot::mem::read(address, value)) return false;
  return aimbot::mem::isPlausiblePointer(value);
}

uintptr_t virtualFunction(void *object, size_t index) {
  uintptr_t vtable = 0;
  if (!object ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(object), vtable) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(vtable))) {
    return 0;
  }
  uintptr_t fn = 0;
  if (!aimbot::mem::read(vtable + index * sizeof(uintptr_t), fn)) return 0;
  return aimbot::mem::isGameAddress(reinterpret_cast<void *>(fn)) ? fn : 0;
}

bool inventoryItems(void *inventory, uintptr_t &begin, uintptr_t &end);
void *findRequestBuilder(void *root, uintptr_t requestBuilderVtable);
bool fillSlotInfo(ItemStackRequestSlotInfo &out, uint8_t container, uint8_t slot,
                  const void *stack);
void *findPacketSender(void *client, uintptr_t base);
bool openHiddenInventory(void *player, uintptr_t base, void *sender);
bool closeHiddenInventory(uintptr_t base, void *sender);
void advanceHiddenSession();
void inventoryRequestSlot(int slot, uint8_t &container, uint8_t &requestSlot) {
  // BDS/1.26 uses CombinedHotbarAndInventory for the whole 0..35 player
  // inventory, exactly like the vanilla container UI path.
  container = 12;
  requestSlot = static_cast<uint8_t>(slot);
}
bool sendModernSwapSlots(void *player, uint8_t sourceContainer,
                         uint8_t sourceSlot, const void *sourceStack,
                         uint8_t destContainer, uint8_t destSlot,
                         const void *destStack);
bool legacySwapStacks(void *player, int inventorySlot,
                      const void *inventoryStack, const void *offhandStack,
                      bool expectOffhandTotem);
// 0 = not sent, 1 = modern request sent (local stack unchanged),
// 2 = legacy setters applied locally and sent.
int sendSwapRequest(void *player, int sourceSlot, int offhandSlot);
int sendRestoreRequest(void *player, int originalSlot, int offhandSlot);

bool isEmptyStack(const void *stack) {
  if (!stack) return true;
  uint8_t count = 0;
  uint8_t valid = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + 0x22, count) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + 0x23, valid)) {
    return true;
  }
  return count == 0 || valid == 0;
}

void *validInventory(void *candidate) {
  if (!candidate) return nullptr;
  // Не требуем конкретный vtable-индекс getItem: он уже сдвигался между
  // ревизиями. Проверяем сам FillingContainer: валидный вектор 36–64
  // ItemStack по смещению mItems.
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!inventoryItems(candidate, begin, end)) return nullptr;
  return candidate;
}

void *scanForInventory(void *object, uintptr_t first, uintptr_t last) {
  if (!object) return nullptr;
  const uintptr_t base = reinterpret_cast<uintptr_t>(object);
  for (uintptr_t offset = first; offset <= last; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(base + offset, candidate)) continue;
    if (void *valid = validInventory(reinterpret_cast<void *>(candidate))) {
      return valid;
    }
  }
  return nullptr;
}

void *playerInventory(void *player) {
  uintptr_t proxy = 0;
  uintptr_t container = 0;
  if (readPointer(reinterpret_cast<uintptr_t>(player) + kPlayerInventory,
                  proxy) &&
      readPointer(proxy + kPlayerInventoryContainer, container)) {
    if (void *valid = validInventory(reinterpret_cast<void *>(container))) {
      return valid;
    }
    if (void *valid = scanForInventory(reinterpret_cast<void *>(proxy), 0x20,
                                       0x300)) {
      return valid;
    }
  }
  if (void *valid = scanForInventory(player, 0x100, 0x900)) return valid;
  return validInventory(gameecs::handItemContainer(player));
}

bool inventoryItems(void *inventory, uintptr_t &begin, uintptr_t &end) {
  if (!inventory) return false;
  if (!readPointer(reinterpret_cast<uintptr_t>(inventory) + kContainerItems,
                   begin) ||
      !readPointer(reinterpret_cast<uintptr_t>(inventory) + kContainerItems +
                       sizeof(uintptr_t),
                   end)) {
    return false;
  }
  if (end < begin || (end - begin) % kItemStackSize != 0) return false;
  const size_t count = (end - begin) / kItemStackSize;
  return count >= kMaxSlots && count <= 64;
}

void *itemAt(void *inventory, int slot) {
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (slot < 0 || slot >= static_cast<int>(kMaxSlots) ||
      !inventoryItems(inventory, begin, end)) {
    return nullptr;
  }
  return reinterpret_cast<void *>(
      begin + static_cast<uintptr_t>(slot) * kItemStackSize);
}

int findEmptySlot(void *inventory, int excluded) {
  for (int slot = 0; slot < static_cast<int>(kMaxSlots); ++slot) {
    if (slot == excluded) continue;
    void *stack = itemAt(inventory, slot);
    if (stack && isEmptyStack(stack)) return slot;
  }
  return -1;
}

int offhandSlotIndex(void *player) {
  // На client-сборках hand-контейнер бывает как 2-слотовым
  // (main/offhand), так и 1-слотовым (только offhand).
  if (gameecs::handItemStack(player, kOffhandSlotPreferred)) {
    return kOffhandSlotPreferred;
  }
  return 0;
}

const void *offhandItem(void *player) {
  return gameecs::handItemStack(player, offhandSlotIndex(player));
}

bool equipOffhand(void *player, const void *item) {
  const uintptr_t fn = virtualFunction(player, kSetOffhandSlotVtableIndex);
  if (!fn || !item) return false;
  reinterpret_cast<ActorOffhandFn>(fn)(player, item);
  // В survival Actor::setOffhandSlot иногда не обновляет hand-контейнер
  // до серверного подтверждения. Проверяем и при необходимости пишем
  // напрямую в offhand-слот контейнера (тот же ItemStack, без дубля).
  if (isTotem(const_cast<void *>(offhandItem(player)))) return true;
  void *hand = gameecs::handItemContainer(player);
  return hand && setInventorySlot(hand, offhandSlotIndex(player), item);
}

bool setInventorySlot(void *inventory, int slot, const void *item) {
  const uintptr_t fn = virtualFunction(inventory, kSetItemVtableIndex);
  if (!fn || !item) return false;
  reinterpret_cast<ContainerSetItemFn>(fn)(inventory, slot, item);
  return true;
}

std::string itemIdentifier(void *stack) {
  // Никаких прямых вызовов Item::getDescriptionId: неверный слот/ABI
  // ронял игру (SIGSEGV в libminecraftpe из AutoSwap). Читатель GameEcs
  // проверяет ItemStack/Item и читает имя только после safeRead.
  return gameecs::stackItemName(reinterpret_cast<uintptr_t>(stack));
}

bool isTotemName(std::string identifier) {
  std::replace(identifier.begin(), identifier.end(), ' ', '_');
  for (char &ch : identifier) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return identifier.find("totem_of_undying") != std::string::npos;
}

bool isTotem(void *stack) {
  // Оба способа проверяются всегда: getDescriptionId может вернуть непустой,
  // но не тот identifier (descriptor/локализованное имя).
  if (isTotemName(itemIdentifier(stack))) return true;
  return isTotemName(
      gameecs::stackItemName(reinterpret_cast<uintptr_t>(stack)));
}

bool equippedTotemIsExpected(void *player) {
  return isTotem(const_cast<void *>(offhandItem(player)));
}

void setError(int outcome) {
  g_lastResult.store(outcome, std::memory_order_relaxed);
  g_status.store(outcome, std::memory_order_relaxed);
  g_armed.store(false, std::memory_order_relaxed);
}

void setEquipped(int slot) {
  g_originalSlot.store(slot, std::memory_order_relaxed);
  g_lastResult.store(1, std::memory_order_relaxed);
  g_status.store(2, std::memory_order_relaxed);
  g_armed.store(true, std::memory_order_relaxed);
}

void dumpInventory(void *player, void *inventory) {
  uintptr_t begin = 0;
  uintptr_t end = 0;
  if (!inventory) {
    diagLog(kTag, "inventory read failed: player=%p", player);
    return;
  }
  if (!inventoryItems(inventory, begin, end)) {
    diagLog(kTag, "invalid container begin=%p end=%p (player=%p inventory=%p)",
            reinterpret_cast<void *>(begin), reinterpret_cast<void *>(end),
            player, inventory);
    return;
  }
  const int count = static_cast<int>((end - begin) / kItemStackSize);
  diagLog(kTag, "inventory slots=%d", count);
  for (int slot = 0; slot < count && slot < 64; ++slot) {
    const std::string name = itemIdentifier(
        reinterpret_cast<void *>(begin + slot * kItemStackSize));
    if (!name.empty()) diagLog(kTag, "slot %d = %s", slot, name.c_str());
  }
}

void *findRequestBuilder(void *root, uintptr_t requestBuilderVtable) {
  if (!root || !requestBuilderVtable) return nullptr;
  const uintptr_t base = reinterpret_cast<uintptr_t>(root);
  // Only scan direct fields. A recursive scan used per-field process_vm_readv
  // and could block the game thread long enough for Android to kill the app.
  for (uintptr_t offset = 0; offset < 0x3000; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(base + offset, candidate)) continue;
    uintptr_t vtable = 0;
    if (!aimbot::mem::read(candidate, vtable)) continue;
    if (vtable == requestBuilderVtable) {
      return reinterpret_cast<void *>(candidate);
    }
  }
  return nullptr;
}

using SendToServerFn = void (*)(void *, void *);
using PacketCtorFn = void (*)(void *);

bool objectHasVtable(uintptr_t object, uintptr_t expectedVtable) {
  uintptr_t vtable = 0;
  return object &&
         aimbot::mem::read(object, vtable) &&
         vtable == expectedVtable;
}

void *findPacketSender(void *client, uintptr_t base) {
  if (!client || !base) return nullptr;
  const uintptr_t expected = base + kLoopbackPacketSenderVtable;
  const uintptr_t root = reinterpret_cast<uintptr_t>(client);

  // ClientInstance::mPacketSender was +0x1D0 on the Windows build. Keep the
  // neighbouring network fields as fast paths before falling back to a scan.
  constexpr uintptr_t kDirectOffsets[] = {
      0x1D0, 0x1D8, 0x1E0, 0x1E8, 0x1F0, 0x200, 0x208, 0x98, 0xA8, 0xB0};
  for (uintptr_t offset : kDirectOffsets) {
    uintptr_t candidate = 0;
    if (readPointer(root + offset, candidate) &&
        objectHasVtable(candidate, expected)) {
      diagLog(kTag, "packet sender at client+0x%zx = %p", offset,
              reinterpret_cast<void *>(candidate));
      return reinterpret_cast<void *>(candidate);
    }
    uintptr_t nested = 0;
    if (readPointer(root + offset, nested)) {
      for (uintptr_t inner : kDirectOffsets) {
        uintptr_t child = 0;
        if (readPointer(nested + inner, child) &&
            objectHasVtable(child, expected)) {
          diagLog(kTag, "packet sender at [client+0x%zx]+0x%zx = %p", offset,
                  inner, reinterpret_cast<void *>(child));
          return reinterpret_cast<void *>(child);
        }
      }
    }
  }

  // Direct fields of ClientInstance.
  for (uintptr_t offset = 0; offset < 0x2000; offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(root + offset, candidate)) continue;
    if (objectHasVtable(candidate, expected)) {
      diagLog(kTag, "packet sender scan client+0x%zx = %p", offset,
              reinterpret_cast<void *>(candidate));
      return reinterpret_cast<void *>(candidate);
    }
  }

  // One nested level: ClientInstance holds Level/NetworkSystem, which owns the
  // sender. Limit the number of children so the scan stays bounded.
  int children = 0;
  for (uintptr_t offset = 0; offset < 0x2000 && children < 64;
       offset += sizeof(uintptr_t)) {
    uintptr_t candidate = 0;
    if (!readPointer(root + offset, candidate)) continue;
    if (aimbot::mem::isGameAddress(reinterpret_cast<void *>(candidate))) {
      continue;
    }
    ++children;
    for (uintptr_t inner = 0; inner < 0x300; inner += sizeof(uintptr_t)) {
      uintptr_t child = 0;
      if (readPointer(candidate + inner, child) &&
          objectHasVtable(child, expected)) {
        diagLog(kTag, "packet sender nested [client+0x%zx]+0x%zx = %p", offset,
                inner, reinterpret_cast<void *>(child));
        return reinterpret_cast<void *>(child);
      }
    }
  }
  diagLog(kTag, "packet sender not found (client=%p expectedVt=%p)", client,
          reinterpret_cast<void *>(expected));
  return nullptr;
}

bool sendToServer(void *sender, void *packet) {
  if (!sender || !packet) return false;
  uintptr_t vtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(sender), vtable)) {
    return false;
  }
  uintptr_t fn = 0;
  if (!aimbot::mem::read(vtable + kSendToServerVtableIndex * sizeof(uintptr_t),
                         fn) ||
      !aimbot::mem::isGameAddress(reinterpret_cast<void *>(fn))) {
    diagLog(kTag, "sendToServer: invalid slot sender=%p vt=%p fn=%p", sender,
            reinterpret_cast<void *>(vtable), reinterpret_cast<void *>(fn));
    return false;
  }
  reinterpret_cast<SendToServerFn>(fn)(sender, packet);
  return true;
}

void *createRawPacket(uintptr_t base, uintptr_t ctor, size_t size) {
  void *packet = std::malloc(size);
  if (!packet) return nullptr;
  std::memset(packet, 0, size);
  reinterpret_cast<PacketCtorFn>(base + ctor)(packet);
  return packet;
}

bool openHiddenInventory(void *player, uintptr_t base, void *sender) {
  if (!player || !base || !sender) return false;
  int64_t runtime = 0;
  if (!gameecs::runtimeId(player, runtime) || runtime <= 0) {
    diagLog(kTag, "hidden open: runtime id unavailable");
    return false;
  }
  void *packet = createRawPacket(base, kPlayerActionCtor, kPlayerActionSize);
  if (!packet) return false;
  *reinterpret_cast<uint8_t *>(static_cast<char *>(packet) + 0x30) =
      kPlayerActionOpenInventory;
  *reinterpret_cast<int64_t *>(static_cast<char *>(packet) + 0x38) = runtime;
  const bool sent = sendToServer(sender, packet);
  std::free(packet);
  diagLog(kTag, "hidden open runtime=%lld sent=%d sender=%p",
          static_cast<long long>(runtime), sent ? 1 : 0, sender);
  return sent;
}

bool closeHiddenInventory(uintptr_t base, void *sender) {
  if (!base || !sender) return false;
  void *packet = createRawPacket(base, kContainerCloseCtor,
                                 kContainerCloseSize);
  if (!packet) return false;
  auto *bytes = static_cast<uint8_t *>(packet);
  bytes[0x2c] = 0;    // container id: inventory
  bytes[0x2d] = 0xff; // container type / server-initiated sentinel
  bytes[0x2e] = 0;
  const bool sent = sendToServer(sender, packet);
  std::free(packet);
  diagLog(kTag, "hidden close sent=%d sender=%p", sent ? 1 : 0, sender);
  return sent;
}

void advanceHiddenSession() {
  if (!g_hidden.active) return;
  const int64_t now = nowMs();
  const int64_t elapsed = now - g_hidden.started;

  if (g_hidden.phase == 1 && now - g_hidden.phaseStart >= kOpenAckDelayMs) {
    uintptr_t vtable = 0;
    bool valid = aimbot::mem::read(
        reinterpret_cast<uintptr_t>(g_hidden.builder), vtable);
    if (!valid || vtable != g_hidden.base + kRequestBuilderVtable) {
      diagLog(kTag, "hidden session: builder invalid vt=%p, abort",
              reinterpret_cast<void *>(vtable));
      closeHiddenInventory(g_hidden.base, g_hidden.sender);
      g_hidden = HiddenSwapSession{};
      return;
    }
    uint8_t gate = 0;
    aimbot::mem::read(reinterpret_cast<uintptr_t>(g_hidden.builder) + 0x8, gate);
    if (gate == 0) {
      const uint8_t enabled = 1;
      aimbot::mem::write(reinterpret_cast<uintptr_t>(g_hidden.builder) + 0x8,
                         enabled);
      diagLog(kTag, "hidden session: gate forced 0 -> 1");
    }
    reinterpret_cast<RequestLifecycleFn>(g_hidden.base + kTakeRequest)(
        g_hidden.builder);
    uintptr_t queued = 0;
    aimbot::mem::read(reinterpret_cast<uintptr_t>(g_hidden.builder) + 0x68,
                      queued);
    reinterpret_cast<RequestLifecycleFn>(g_hidden.base + kFlushRequests)(
        g_hidden.builder);
    diagLog(kTag, "hidden session: request flushed after open delay queue=%p",
            reinterpret_cast<void *>(queued));
    g_hidden.phase = 2;
    g_hidden.phaseStart = now;
    return;
  }

  const bool responseWindowPassed =
      g_hidden.phase == 2 && now - g_hidden.phaseStart >= kResponseWaitMs;
  if (responseWindowPassed || elapsed >= kSessionTimeoutMs) {
    closeHiddenInventory(g_hidden.base, g_hidden.sender);
    diagLog(kTag, "hidden session: closed phase=%d elapsed=%lldms",
            g_hidden.phase, static_cast<long long>(elapsed));
    g_hidden = HiddenSwapSession{};
  }
}

bool fillSlotInfo(ItemStackRequestSlotInfo &out, uint8_t container, uint8_t slot,
                  const void *stack) {
  std::memset(&out, 0, sizeof(out));
  out.container = container;
  out.slot = slot;
  // Empty slots must carry an empty net-id variant. Copying +0x80 from an
  // empty ItemStack can preserve a stale server/request id and makes the
  // server reject the whole request.
  if (!stack || isEmptyStack(stack)) return true;
  return aimbot::mem::read(reinterpret_cast<uintptr_t>(stack) + kItemStackNetId,
                           out.netId.bytes, sizeof(out.netId.bytes));
}

bool sendModernSwapSlots(void *player, uint8_t sourceContainer,
                          uint8_t sourceSlot, const void *sourceStack,
                          uint8_t destContainer, uint8_t destSlot,
                          const void *destStack) {
  if (!player || !sourceStack) return false;
  void *client = ClientBridge::instance().getClientInstance();
  uintptr_t playerVtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(player), playerVtable)) {
    return false;
  }
  const uintptr_t base = aimbot::mem::gameBase(
      reinterpret_cast<const void *>(playerVtable));
  if (!base) return false;
  if (g_hidden.active) {
    diagLog(kTag, "server path: hidden session already active");
    return false;
  }
  void *sender = findPacketSender(client, base);
  if (!sender) {
    diagLog(kTag, "server path: packet sender unavailable");
    return false;
  }
  // ItemStackRequest is only accepted while the server thinks a container is
  // open. The vanilla client sends PlayerAction(OpenInventory) for that.
  if (!openHiddenInventory(player, base, sender)) return false;
  const auto abortHidden = [&]() {
    closeHiddenInventory(base, sender);
    return false;
  };

  const uintptr_t vtable = base + kRequestBuilderVtable;
  void *builder = findRequestBuilder(player, vtable);
  if (!builder) builder = findRequestBuilder(client, vtable);
  if (!builder) {
    diagLog(kTag, "server path: request builder not found (player=%p client=%p)",
            player, client);
    return abortHidden();
  }

  uintptr_t netManager = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(builder) + 0x10, netManager);
  if (!aimbot::mem::isPlausiblePointer(netManager)) {
    diagLog(kTag, "server path: invalid builder=%p net=%p", builder,
            reinterpret_cast<void *>(netManager));
    return abortHidden();
  }

  int32_t sourceTag = -1;
  int32_t sourceId = 0;
  int32_t destTag = -1;
  int32_t destId = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(sourceStack) + kItemStackNetIdTag,
                    sourceTag);
  aimbot::mem::read(reinterpret_cast<uintptr_t>(sourceStack) + kItemStackNetIdValue,
                    sourceId);
  if (destStack) {
    aimbot::mem::read(reinterpret_cast<uintptr_t>(destStack) + kItemStackNetIdTag,
                      destTag);
    aimbot::mem::read(reinterpret_cast<uintptr_t>(destStack) + kItemStackNetIdValue,
                      destId);
  }
  diagLog(kTag, "server path: ids src tag=%d id=%d dst tag=%d id=%d empty=%d",
          sourceTag, sourceId, destTag, destId,
          destStack ? (isEmptyStack(destStack) ? 1 : 0) : -1);
  // tag 0 is the authoritative server stack id (value > 0 for non-empty
  // stacks). tag 1/2 are client-side predicted ids and must never be sent.
  if (sourceTag != 0 || sourceId <= 0) {
    diagLog(kTag, "server path: source is not server-authoritative (tag=%d id=%d)",
            sourceTag, sourceId);
    return abortHidden();
  }
  if (destStack && !isEmptyStack(destStack) &&
      (destTag != 0 || destId <= 0)) {
    diagLog(kTag, "server path: destination is not server-authoritative (tag=%d id=%d)",
            destTag, destId);
    return abortHidden();
  }

  ItemStackRequestSlotInfo src{};
  ItemStackRequestSlotInfo dst{};
  if (!fillSlotInfo(src, sourceContainer, sourceSlot, sourceStack) ||
      !fillSlotInfo(dst, destContainer, destSlot, destStack)) {
    diagLog(kTag, "server path: slot info read failed");
    return abortHidden();
  }

  void *actionAB = nullptr;
  void *actionBA = nullptr;
  const auto makeSwap =
      reinterpret_cast<MakeSwapActionFn>(base + kMakeSwapAction);
  makeSwap(&actionAB, &src, &dst);
  makeSwap(&actionBA, &dst, &src);
  if (!actionAB || !actionBA) {
    diagLog(kTag, "server path: action allocation failed");
    return abortHidden();
  }

  reinterpret_cast<InitRequestFn>(base + kInitRequest)(builder, 1);
  uintptr_t requestData = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(builder) + 0x60, requestData);
  if (!aimbot::mem::isPlausiblePointer(requestData)) {
    diagLog(kTag, "server path: init failed builder=%p data=%p", builder,
            reinterpret_cast<void *>(requestData));
    return abortHidden();
  }
  diagLog(kTag,
          "server path: builder=%p net=%p data=%p src=%u/%u dst=%u/%u "
          "srcId=%d dstId=%d",
          builder, reinterpret_cast<void *>(netManager),
          reinterpret_cast<void *>(requestData), src.container, src.slot,
          dst.container, dst.slot, sourceId, destId);
  reinterpret_cast<AddRequestActionFn>(base + kAddRequestAction)(builder,
                                                                 &actionAB);
  if (actionAB) {
    diagLog(kTag, "server path: first action rejected type=%u",
            static_cast<unsigned>(reinterpret_cast<uint8_t *>(actionAB)[0x58]));
    return abortHidden();
  }
  reinterpret_cast<AddRequestActionFn>(base + kAddRequestAction)(builder,
                                                                 &actionBA);
  if (actionBA) {
    diagLog(kTag, "server path: second action rejected type=%u",
            static_cast<unsigned>(reinterpret_cast<uint8_t *>(actionBA)[0x58]));
    return abortHidden();
  }
  diagLog(kTag, "server path: add done");
  uintptr_t queueBefore = 0;
  aimbot::mem::read(reinterpret_cast<uintptr_t>(builder) + 0x68, queueBefore);
  diagLog(kTag, "server path: request prepared, waiting open ack queue=%p",
          reinterpret_cast<void *>(queueBefore));
  g_hidden.active = true;
  g_hidden.builder = builder;
  g_hidden.sender = sender;
  g_hidden.base = base;
  g_hidden.phase = 1;
  g_hidden.phaseStart = nowMs();
  g_hidden.started = g_hidden.phaseStart;
  g_hidden.sourceSlot = static_cast<int>(sourceSlot);
  g_hidden.destSlot = static_cast<int>(destSlot);
  diagLog(kTag, "server swap queued slot=%d offhand=%d srcId=%d",
          static_cast<int>(sourceSlot), static_cast<int>(destSlot), sourceId);
  return true;
}

bool legacySwapStacks(void *player, int inventorySlot,
                      const void *inventoryStack, const void *offhandStack,
                      bool expectOffhandTotem) {
  if (!player || inventorySlot < 0 || !inventoryStack || !offhandStack) {
    return false;
  }
  uintptr_t playerVtable = 0;
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(player), playerVtable)) {
    return false;
  }
  const uintptr_t base = aimbot::mem::gameBase(
      reinterpret_cast<const void *>(playerVtable));
  if (!base) return false;
  const uintptr_t setItem = virtualFunction(player, kPlayerSetItemVtableIndex);
  const uintptr_t setOffhand =
      virtualFunction(player, kSetOffhandSlotVtableIndex);
  if (!setItem || !setOffhand) {
    diagLog(kTag, "legacy path: missing setters setItem=%p offhand=%p",
            reinterpret_cast<void *>(setItem),
            reinterpret_cast<void *>(setOffhand));
    return false;
  }

  alignas(16) unsigned char inventoryCopy[kItemStackSize]{};
  alignas(16) unsigned char offhandCopy[kItemStackSize]{};
  const auto copy = reinterpret_cast<ItemStackCopyFn>(base + kItemStackCopyCtor);
  copy(inventoryCopy, inventoryStack);
  copy(offhandCopy, offhandStack);

  diagLog(kTag, "legacy path: setItem slot=%d set=%p offhand set=%p",
          inventorySlot, reinterpret_cast<void *>(setItem),
          reinterpret_cast<void *>(setOffhand));
  reinterpret_cast<SetPlayerItemFn>(setItem)(player, inventorySlot,
                                             offhandCopy);
  reinterpret_cast<ActorOffhandFn>(setOffhand)(player, inventoryCopy);
  // Do not call Player::sendInventoryTransaction() here. On 1.26.60 it builds
  // a fresh transaction through 0x108249b4 and throws std::bad_array_new_length
  // (SIGABRT). The setters already queue real InventoryActions on player+0x9d8;
  // the normal player tick flushes that manager.
  diagLog(kTag, "legacy path: actions queued");

  // Verify the game's own setter actually applied the change. If it silently
  // no-op'd (e.g. player is in a state where inventory writes are blocked),
  // the caller must fall back instead of assuming a swap happened.
  void *inventory = playerInventory(player);
  const bool applied = expectOffhandTotem
                           ? isTotem(const_cast<void *>(offhandItem(player)))
                           : isTotem(itemAt(inventory, inventorySlot));
  if (!applied) {
    diagLog(kTag, "legacy path: setter did not apply (slot=%d expectOffhand=%d)",
            inventorySlot, expectOffhandTotem ? 1 : 0);
    return false;
  }
  return true;
}

int sendSwapRequest(void *player, int sourceSlot, int offhandSlot) {
  (void)offhandSlot;
  if (!player || sourceSlot < 0) return 0;
  void *inventory = playerInventory(player);
  void *source = itemAt(inventory, sourceSlot);
  void *offhand = const_cast<void *>(offhandItem(player));
  if (!source || !offhand) return 0;
  uint8_t container = 0;
  uint8_t requestSlot = 0;
  inventoryRequestSlot(sourceSlot, container, requestSlot);
  if (sendModernSwapSlots(player, container, requestSlot, source,
                          kContainerOffhand, kOffhandRequestSlot, offhand)) {
    return 1;
  }
  if (legacySwapStacks(player, sourceSlot, source, offhand, true)) return 2;
  return 0;
}

int sendRestoreRequest(void *player, int originalSlot, int offhandSlot) {
  (void)offhandSlot;
  if (!player || originalSlot < 0) return 0;
  void *inventory = playerInventory(player);
  void *offhand = const_cast<void *>(offhandItem(player));
  if (!offhand) return 0;
  void *destination = itemAt(inventory, originalSlot);
  uint8_t container = 0;
  uint8_t requestSlot = 0;
  inventoryRequestSlot(originalSlot, container, requestSlot);
  if (sendModernSwapSlots(player, kContainerOffhand, kOffhandRequestSlot,
                          offhand, container, requestSlot, destination)) {
    return 1;
  }
  if (legacySwapStacks(player, originalSlot, offhand, destination, false)) {
    return 2;
  }
  return 0;
}

bool rawSwapStacks(void *a, void *b) {
  if (!a || !b || a == b) return false;
  unsigned char left[kItemStackSize]{};
  unsigned char right[kItemStackSize]{};
  if (!aimbot::mem::read(reinterpret_cast<uintptr_t>(a), left,
                         sizeof(left)) ||
      !aimbot::mem::read(reinterpret_cast<uintptr_t>(b), right,
                         sizeof(right))) {
    return false;
  }
  return aimbot::mem::write(reinterpret_cast<uintptr_t>(a), right,
                            sizeof(right)) &&
         aimbot::mem::write(reinterpret_cast<uintptr_t>(b), left,
                            sizeof(left));
}

void notifyOffhand(void *player) {
  const uintptr_t fn = virtualFunction(player, kSetOffhandSlotVtableIndex);
  const void *hand = offhandItem(player);
  if (!fn || !hand) return;
  // setOffhandSlot копирует текущий hand stack сам в себя и, если игра
  // поддерживает транзакцию, отправляет обновление; raw-swap уже изменил
  // клиентский контейнер, поэтому визуально операция не зависит от ответа.
  reinterpret_cast<ActorOffhandFn>(fn)(player, hand);
}

} // namespace

InventorySwap &InventorySwap::instance() {
  static InventorySwap instance;
  return instance;
}

void InventorySwap::reset() {
  g_action.store(static_cast<int>(Pending::None), std::memory_order_relaxed);
  g_lastResult.store(0, std::memory_order_relaxed);
  g_status.store(0, std::memory_order_relaxed);
  g_originalSlot.store(-1, std::memory_order_relaxed);
  g_armed.store(false, std::memory_order_relaxed);
}

void InventorySwap::request(bool enabled) {
  diagLog(kTag, "request: enabled=%d previous_status=%d original_slot=%d",
          enabled ? 1 : 0, g_status.load(std::memory_order_relaxed),
          g_originalSlot.load(std::memory_order_relaxed));
  g_status.store(enabled ? 1 : 0, std::memory_order_relaxed);
  g_action.store(static_cast<int>(enabled ? Pending::On : Pending::Off),
                 std::memory_order_release);
}

void InventorySwap::update() {
  advanceHiddenSession();
  // A requested action waits until the previous hidden session has flushed
  // its request and closed, otherwise two container sessions overlap and the
  // server rejects both.
  if (g_hidden.active) return;
  const Pending pending = static_cast<Pending>(g_action.exchange(
      static_cast<int>(Pending::None), std::memory_order_acq_rel));
  if (pending == Pending::None) return;

  void *player = ClientBridge::instance().getLocalPlayer();
  if (!player) {
    setError(-3);
    g_originalSlot.store(-1, std::memory_order_relaxed);
    return;
  }
  void *inventory = playerInventory(player);
  if (!inventory) {
    diagLog(kTag, "container unavailable player=%p", player);
    setError(-2);
    return;
  }

  const void *hand = offhandItem(player);
  if (!hand) {
    setError(-2);
    return;
  }

  if (pending == Pending::On) {
    if (isTotem(const_cast<void *>(hand))) {
      if (g_originalSlot.load(std::memory_order_relaxed) < 0) {
        const int empty = findEmptySlot(inventory, -1);
        if (empty >= 0) g_originalSlot.store(empty, std::memory_order_relaxed);
      }
      g_lastResult.store(1, std::memory_order_relaxed);
      g_status.store(2, std::memory_order_relaxed);
      g_armed.store(true, std::memory_order_relaxed);
      return;
    }

    int source = -1;
    for (int slot = 0; slot < static_cast<int>(kMaxSlots); ++slot) {
      if (isTotem(itemAt(inventory, slot))) {
        source = slot;
        break;
      }
    }
    if (source < 0) {
      dumpInventory(player, inventory);
      setError(-1);
      return;
    }
    void *sourceItem = itemAt(inventory, source);
    if (!sourceItem) {
      setError(-2);
      return;
    }
    const int serverSynced =
        sendSwapRequest(player, source, offhandSlotIndex(player));
    // Legacy setters already moved both stacks locally; only the modern path
    // needs the raw-copy fallback. 0 means neither path worked.
    if (serverSynced != 2 &&
        !rawSwapStacks(const_cast<void *>(hand), sourceItem)) {
      diagLog(kTag, "raw swap on failed hand=%p source=%p", hand, sourceItem);
      setError(-2);
      return;
    }
    if (serverSynced == 0) notifyOffhand(player);
    // Remember the slot the totem came from so disabling swaps the offhand
    // item back into the same slot instead of dumping the totem in the first
    // empty slot and stranding e.g. a shield in the hotbar.
    g_originalSlot.store(source, std::memory_order_relaxed);
    setEquipped(source);
    diagLog(kTag, "equipped totem from slot %d (server=%d)", source,
            serverSynced);
    return;
  }

  int original = g_originalSlot.load(std::memory_order_relaxed);
  if (!isTotem(const_cast<void *>(hand))) {
    g_originalSlot.store(-1, std::memory_order_relaxed);
    g_lastResult.store(2, std::memory_order_relaxed);
    g_status.store(0, std::memory_order_relaxed);
    g_armed.store(false, std::memory_order_relaxed);
    return;
  }

  if (original < 0) {
    const int empty = findEmptySlot(inventory, -1);
    void *target = empty >= 0 ? itemAt(inventory, empty) : nullptr;
    if (!target) {
      setError(-2);
      return;
    }
    const int restored =
        sendRestoreRequest(player, empty, offhandSlotIndex(player));
    if (restored != 2 &&
        !rawSwapStacks(const_cast<void *>(hand), target)) {
      setError(-2);
      return;
    }
    if (restored == 0) notifyOffhand(player);
    g_originalSlot.store(-1, std::memory_order_relaxed);
    g_lastResult.store(2, std::memory_order_relaxed);
    g_status.store(0, std::memory_order_relaxed);
    g_armed.store(false, std::memory_order_relaxed);
    return;
  }

  void *returnedItem = itemAt(inventory, original);
  if (!returnedItem) {
    setError(-2);
    return;
  }
  const int serverSynced =
      sendRestoreRequest(player, original, offhandSlotIndex(player));
  if (serverSynced != 2 &&
      !rawSwapStacks(const_cast<void *>(hand), returnedItem)) {
    setError(-2);
    return;
  }
  if (serverSynced == 0) notifyOffhand(player);
  diagLog(kTag, "server restore=%d", serverSynced);
  g_originalSlot.store(-1, std::memory_order_relaxed);
  g_lastResult.store(2, std::memory_order_relaxed);
  g_status.store(0, std::memory_order_relaxed);
  g_armed.store(false, std::memory_order_relaxed);
  diagLog(kTag, "raw restored offhand; totem returned to slot %d", original);
}

int InventorySwap::status() const {
  return g_status.load(std::memory_order_acquire);
}

int InventorySwap::lastResult() const {
  return g_lastResult.load(std::memory_order_acquire);
}

} // namespace aimbot