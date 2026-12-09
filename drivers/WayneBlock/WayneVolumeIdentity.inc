/* Resolve the actual APFS volume identity, never its discovery-order number.
 * Own property snapshots as well as the matching iterator's media references.
 * An explicit override is accepted only if it has the requested UUID. */
extern "C" int wayne_block_volume_device(const char *uuid, const char *requested,
                                         char *path, unsigned capacity)
{
  if (!uuid || !path || capacity < 16u) return 0;
  path[0] = 0;
  for (uint32_t attempt = 0u; attempt < 64u; attempt++) {
    OSSharedPtr<OSDictionary> matching = IOService::serviceMatching("IOMedia");
    OSSharedPtr<OSIterator> entries = matching ? IOService::getMatchingServices(matching.get()) : nullptr;
    if (!entries) return 0;
    uint32_t visited = 0u;
    while (OSObject *object = entries->getNextObject()) {
      if (++visited > 512u) return 0;
      IOService *media = OSDynamicCast(IOService, object);
      if (!media) continue;
      OSSharedPtr<OSObject> identityProperty = media->copyProperty("UUID");
      OSSharedPtr<OSObject> nameProperty = media->copyProperty("BSD Name");
      OSString *identity = OSDynamicCast(OSString, identityProperty.get());
      OSString *name = OSDynamicCast(OSString, nameProperty.get());
      if (!identity || !name || !uuidTextEqualsIgnoreCase(identity->getCStringNoCopy(), uuid)) continue;
      const char *bsd = name->getCStringNoCopy();
      const size_t length = strlen(bsd);
      if (length < 5u || length > 40u || strncmp(bsd, "disk", 4u) || length + 6u > capacity) continue;
      bool valid = true;
      for (size_t i = 4u; i < length; i++) {
        if ((bsd[i] < '0' || bsd[i] > '9') && bsd[i] != 's') valid = false;
      }
      if (!valid) continue;
      char candidate[48];
      snprintf(candidate, sizeof(candidate), "/dev/%s", bsd);
      if (requested && strcmp(requested, candidate)) continue;
      memcpy(path, candidate, length + 6u);
      IOLog("[wayne-volume] uuid=%s bsd=%s media=%s\n", uuid, path, media->getName());
      return 1;
    }
    IOSleep(10u);
  }
  IOLog("[wayne-volume] uuid=%s has no matching BSD device\n", uuid);
  return 0;
}
