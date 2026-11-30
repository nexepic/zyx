#ifdef ZYX_LAB_CAPACITY_RUN
static volatile std::sig_atomic_t leaseBreakObserved=0;
static void onKernelLeaseBreak(int){leaseBreakObserved=1;}
static int runSingleFd(int argc,char **argv){
 need(argc>=6 && std::string_view(argv[3])=="execute","single-fd FILE execute CAP DEST...");
 need(std::getenv("ZYX_TEST_REUSE_PROPERTY_POOLS") && std::getenv("ZYX_LAB_ALIGN_NO_IDS"),
      "native detached geometry only");
 const size_t limit=std::stoul(argv[4]);
 std::vector<uint64_t> noms;
 for(int i=5;i<argc;++i)noms.push_back(std::stoull(argv[i]));
 File live{::open(argv[2],O_RDWR|O_CLOEXEC)};
 need(live.fd>=0,"no native writable handle; no fallback");
 struct stat identity{};
 need(::fstat(live.fd,&identity)==0 && S_ISREG(identity.st_mode),"not a native regular file");
 const uint64_t original=identity.st_size;
 struct flock gate{};
 gate.l_type=F_WRLCK;gate.l_whence=SEEK_SET;gate.l_start=0;gate.l_len=1;
 if(::fcntl(live.fd,F_OFD_SETLK,&gate)){
  need(errno==EAGAIN || errno==EACCES,"cannot get cooperating OFD fence");
  std::cout<<"BUSY_BEFORE_WRITES\n";return 3;
 }
 const bool kernelLease=std::getenv("ZYX_LAB_REQUIRE_KERNEL_LEASE");
 if(kernelLease){
  struct sigaction action{};
  action.sa_handler=onKernelLeaseBreak;
  action.sa_flags=SA_RESTART;
  sigemptyset(&action.sa_mask);
  need(::sigaction(SIGIO,&action,nullptr)==0 && ::fcntl(live.fd,F_SETOWN,::getpid())==0,"lease notification setup");
  if(::fcntl(live.fd,F_SETLEASE,F_WRLCK)!=0){
   const int reason=errno;
   std::cout<<"KERNEL_LEASE_REFUSED_BEFORE_WRITES errno "<<reason<<'\n';
   return 6;
  }
 }
 const auto leaseStable=[&]{return !kernelLease || (!leaseBreakObserved && ::fcntl(live.fd,F_GETLEASE)==F_WRLCK);};
 const auto nativeIdentity=[&]{
  struct stat held{}, named{};
  return ::fstat(live.fd,&held)==0 && ::stat(argv[2],&named)==0 &&
    held.st_dev==identity.st_dev && held.st_ino==identity.st_ino &&
    held.st_dev==named.st_dev && held.st_ino==named.st_ino && held.st_size==identity.st_size;
 };
 need(nativeIdentity(),"named path disagrees at entry");
 state.nativeBlockedFd=live.fd;
 auto direct=std::make_shared<StorageIO>(nullptr,live.fd,live.fd,StorageIOAccessMode::SIOAM_READ_WRITE,original);
 SuperblockFile rootFile(direct);
 const auto root=rootFile.recover();
 const SuperblockPair::Slots ticket{rootFile.readSlot(0),rootFile.readSlot(1)};
 state.readFd=live.fd;
 state.originalEnd=state.sourceEnd=state.peak=original;
 state.dataRegion=root.data_region_offset;
 state.inventory(direct);
 const auto prepared=state.initiallyUnavailable;
 const off_t actualSize=size(live.fd);
 {
  File privateImage{::memfd_create("zyx-single-fd-plan",MFD_CLOEXEC)};
  need(privateImage.fd>=0 && !__real_ftruncate(privateImage.fd,actualSize),"private image setup");
  state.target=privateImage.fd;
  state.armed=true;
  state.metadataPlan=true;
  auto shadow=std::make_shared<StorageIO>(nullptr,privateImage.fd,privateImage.fd,
       StorageIOAccessMode::SIOAM_READ_WRITE,original);
  HybridPropertyNativeWriteTestAccess::forecastMove(shadow,limit,noms,true);
 }
 need(direct->stats().write_bytes==0 && direct->stats().sync_calls==0,"plan touched execution fd");
 if(!state.composedFits){std::cout<<"CAPACITY_REFUSED_BEFORE_WRITES\n";return 4;}
 // The Python harness inserts a deterministic rename / cooperative lock race
 // here. Nothing has opened the path a second time for reads or writes.
 std::cout<<"PLANNED single_native_inode "<<identity.st_ino<<std::endl;
 std::string line;
 need(std::getline(std::cin,line) && line=="continue","missing continuation");
 if(!leaseStable()){std::cout<<"LEASE_BREAK_BEFORE_WRITES\n";return 7;}
 if(!nativeIdentity()){std::cout<<"PATH_CHANGED_BEFORE_WRITES\n";return 5;}
 need(rootFile.readSlot(0)==ticket[0] && rootFile.readSlot(1)==ticket[1],"roots changed during proof");
 // This is a cooperative Linux lock only; no stock/process opt-out promise.
 // Re-read the retained roots and pool controls through the already-held fd
 // before even native metadata startup could reconcile a control record.
 verifyTrimBoth(direct,ticket,original,original);
 state=State{};
 state.nativeBlockedFd=live.fd;
 state.target=live.fd;
 state.armed=true;
 state.account=true;
 state.originalEnd=state.sourceEnd=state.peak=original;
 state.dataRegion=root.data_region_offset;
 state.inventory(direct);
 need(state.initiallyUnavailable==prepared,"pool controls changed during proof");
 labFrameCreditsLeft=limit;
 for(const auto &[slot,used]:state.initiallyUnavailable)
  labOnlyInitiallyFree[slot]=RSS_METADATA_PAGE_POOL_VALID_FRAME_MASK & ~used;
 labPoolCapacityRestricted=true;
 testRetainPreviousMetadata=true;
 if(!leaseStable()){std::cout<<"LEASE_BREAK_BEFORE_WRITES\n";return 7;}
 if(!nativeIdentity()){std::cout<<"PATH_CHANGED_BEFORE_WRITES\n";return 5;}
 need(rootFile.readSlot(0)==ticket[0] && rootFile.readSlot(1)==ticket[1],"roots changed before execution");
 state.nativeBlockedFd=-1;
 relocate(direct,false);
 guard(direct,"align",original);
 need(!labFrameCreditsLeft && direct->fileSize()==original-RSS_SEGMENT_SIZE,"execution departed from budget");
 outcomes(direct);
 std::cout<<"SINGLE_FD_TRIM capacity "<<limit<<" length "<<original<<" -> "<<direct->fileSize()<<'\n';
 return 0;
}
#endif
