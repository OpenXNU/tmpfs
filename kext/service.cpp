#include <IOKit/IOService.h>

extern "C" {
#include "tmpfs.h"
}

class org_openxnu_tmpfs : public IOService
{
	OSDeclareDefaultStructors(org_openxnu_tmpfs)

public:
	bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(org_openxnu_tmpfs, IOService)

bool
org_openxnu_tmpfs::start(IOService *provider)
{
	return IOService::start(provider) && tmpfs_register() == 0;
}
