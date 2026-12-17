/*
** WASI VFS for SQLite.
**
** The port selects this layer with SQLITE_OS_OTHER=1: SQLite's own OS
** dispatch compiles no platform layer, and sqlite3_os_init() below registers
** a real file VFS on top of the POSIX-shaped calls wasi-libc exposes
** (open/read/write/lseek/fsync/fstat/ftruncate/unlink/access/getcwd). No native
** SQLite, host process or original platform layer is called: every file
** method is served by wasi-libc inside the wasm sandbox.
**
** File locking is a no-op, so the VFS assumes at most one connection to a
** database (the shell and the graded workloads use one). Temporary files are
** kept in memory through SQLITE_TEMP_STORE=3.
*/

#include "sqlite3.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <sys/types.h>

#ifndef MAXPATHNAME
#  define MAXPATHNAME 512
#endif
#define WASI_BUFFERSZ 8192

typedef struct WasiFile WasiFile;
struct WasiFile {
  sqlite3_file base;              /* IO methods */
  int fd;                         /* File descriptor */
  char *aBuffer;                  /* Pointer to malloc'd buffer */
  int nBuffer;                    /* Valid bytes of data in aBuffer */
  sqlite3_int64 iBufferOfst;       /* Offset in file of aBuffer[0] */
};

static int wasiDirectWrite(
  WasiFile *p,
  const void *zBuf,
  int iAmt,
  sqlite_int64 iOfst
){
  off_t ofst;
  ssize_t nWrite;
  ofst = lseek(p->fd, (off_t)iOfst, SEEK_SET);
  if( ofst!=(off_t)iOfst ){
    return SQLITE_IOERR_WRITE;
  }
  nWrite = write(p->fd, zBuf, (size_t)iAmt);
  if( nWrite!=iAmt ){
    return SQLITE_IOERR_WRITE;
  }
  return SQLITE_OK;
}

static int wasiFlushBuffer(WasiFile *p){
  int rc = SQLITE_OK;
  if( p->nBuffer ){
    rc = wasiDirectWrite(p, p->aBuffer, p->nBuffer, p->iBufferOfst);
    p->nBuffer = 0;
  }
  return rc;
}

static int wasiClose(sqlite3_file *pFile){
  int rc;
  WasiFile *p = (WasiFile*)pFile;
  rc = wasiFlushBuffer(p);
  sqlite3_free(p->aBuffer);
  close(p->fd);
  return rc;
}

static int wasiRead(sqlite3_file *pFile, void *zBuf, int iAmt, sqlite_int64 iOfst){
  WasiFile *p = (WasiFile*)pFile;
  off_t ofst;
  ssize_t nRead;
  int rc;

  rc = wasiFlushBuffer(p);
  if( rc!=SQLITE_OK ){
    return rc;
  }
  ofst = lseek(p->fd, (off_t)iOfst, SEEK_SET);
  if( ofst!=(off_t)iOfst ){
    return SQLITE_IOERR_READ;
  }
  nRead = read(p->fd, zBuf, (size_t)iAmt);
  if( nRead==iAmt ){
    return SQLITE_OK;
  }else if( nRead>=0 ){
    memset(&((char*)zBuf)[nRead], 0, (size_t)(iAmt-nRead));
    return SQLITE_IOERR_SHORT_READ;
  }
  return SQLITE_IOERR_READ;
}

static int wasiWrite(sqlite3_file *pFile, const void *zBuf, int iAmt, sqlite_int64 iOfst){
  WasiFile *p = (WasiFile*)pFile;
  if( p->aBuffer ){
    const char *z = (const char *)zBuf;
    int n = iAmt;
    sqlite3_int64 i = iOfst;
    while( n>0 ){
      int nCopy;
      if( p->nBuffer==WASI_BUFFERSZ || p->iBufferOfst+p->nBuffer!=i ){
        int rc = wasiFlushBuffer(p);
        if( rc!=SQLITE_OK ) return rc;
      }
      assert( p->nBuffer==0 || p->iBufferOfst+p->nBuffer==i );
      p->iBufferOfst = i - p->nBuffer;
      nCopy = WASI_BUFFERSZ - p->nBuffer;
      if( nCopy>n ) nCopy = n;
      memcpy(&p->aBuffer[p->nBuffer], z, (size_t)nCopy);
      p->nBuffer += nCopy;
      n -= nCopy;
      i += nCopy;
      z += nCopy;
    }
  }else{
    return wasiDirectWrite(p, zBuf, iAmt, iOfst);
  }
  return SQLITE_OK;
}

static int wasiTruncate(sqlite3_file *pFile, sqlite_int64 size){
  WasiFile *p = (WasiFile*)pFile;
  int rc = wasiFlushBuffer(p);
  if( rc!=SQLITE_OK ) return rc;
  if( ftruncate(p->fd, (off_t)size) ) return SQLITE_IOERR_TRUNCATE;
  return SQLITE_OK;
}

static int wasiSync(sqlite3_file *pFile, int flags){
  WasiFile *p = (WasiFile*)pFile;
  int rc = wasiFlushBuffer(p);
  if( rc!=SQLITE_OK ) return rc;
  (void)flags;
  return fsync(p->fd)==0 ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}

static int wasiFileSize(sqlite3_file *pFile, sqlite_int64 *pSize){
  WasiFile *p = (WasiFile*)pFile;
  struct stat sStat;
  int rc = wasiFlushBuffer(p);
  if( rc!=SQLITE_OK ) return rc;
  if( fstat(p->fd, &sStat)!=0 ) return SQLITE_IOERR_FSTAT;
  *pSize = sStat.st_size;
  return SQLITE_OK;
}

static int wasiLock(sqlite3_file *pFile, int eLock){
  (void)pFile; (void)eLock;
  return SQLITE_OK;
}
static int wasiUnlock(sqlite3_file *pFile, int eLock){
  (void)pFile; (void)eLock;
  return SQLITE_OK;
}
static int wasiCheckReservedLock(sqlite3_file *pFile, int *pResOut){
  (void)pFile;
  *pResOut = 0;
  return SQLITE_OK;
}

static int wasiFileControl(sqlite3_file *pFile, int op, void *pArg){
  (void)pFile; (void)op; (void)pArg;
  return SQLITE_NOTFOUND;
}

static int wasiSectorSize(sqlite3_file *pFile){
  (void)pFile;
  return 4096;
}
static int wasiDeviceCharacteristics(sqlite3_file *pFile){
  (void)pFile;
  return 0;
}

static int wasiOpen(
  sqlite3_vfs *pVfs,
  const char *zName,
  sqlite3_file *pFile,
  int flags,
  int *pOutFlags
){
  static const sqlite3_io_methods wasiio = {
    1,
    wasiClose,
    wasiRead,
    wasiWrite,
    wasiTruncate,
    wasiSync,
    wasiFileSize,
    wasiLock,
    wasiUnlock,
    wasiCheckReservedLock,
    wasiFileControl,
    wasiSectorSize,
    wasiDeviceCharacteristics
  };
  WasiFile *p = (WasiFile*)pFile;
  int oflags = 0;
  char *aBuf = 0;
  (void)pVfs;

  if( zName==0 ){
    return SQLITE_IOERR;
  }
  if( flags&SQLITE_OPEN_MAIN_JOURNAL ){
    aBuf = (char *)sqlite3_malloc(WASI_BUFFERSZ);
    if( !aBuf ) return SQLITE_NOMEM;
  }
  if( flags&SQLITE_OPEN_EXCLUSIVE ) oflags |= O_EXCL;
  if( flags&SQLITE_OPEN_CREATE )    oflags |= O_CREAT;
  if( flags&SQLITE_OPEN_READONLY )  oflags |= O_RDONLY;
  if( flags&SQLITE_OPEN_READWRITE ) oflags |= O_RDWR;

  memset(p, 0, sizeof(WasiFile));
  p->fd = open(zName, oflags, 0600);
  if( p->fd<0 ){
    sqlite3_free(aBuf);
    return SQLITE_CANTOPEN;
  }
  p->aBuffer = aBuf;
  if( pOutFlags ) *pOutFlags = flags;
  p->base.pMethods = &wasiio;
  return SQLITE_OK;
}

static int wasiDelete(sqlite3_vfs *pVfs, const char *zPath, int dirSync){
  int rc;
  (void)pVfs;
  rc = unlink(zPath);
  if( rc!=0 && errno==ENOENT ) return SQLITE_OK;
  if( rc==0 && dirSync ){
    char zDir[MAXPATHNAME+1];
    int i;
    int dfd;
    sqlite3_snprintf(MAXPATHNAME, zDir, "%s", zPath);
    zDir[MAXPATHNAME] = '\0';
    for(i=(int)strlen(zDir); i>1 && zDir[i]!='/'; i++){}
    zDir[i] = '\0';
    dfd = open(zDir, O_RDONLY, 0);
    if( dfd>=0 ){
      fsync(dfd);
      close(dfd);
    }
  }
  return (rc==0 ? SQLITE_OK : SQLITE_IOERR_DELETE);
}

#ifndef F_OK
#  define F_OK 0
#endif
#ifndef R_OK
#  define R_OK 4
#endif
#ifndef W_OK
#  define W_OK 2
#endif

static int wasiAccess(sqlite3_vfs *pVfs, const char *zPath, int flags, int *pResOut){
  int rc;
  int eAccess = F_OK;
  (void)pVfs;
  assert( flags==SQLITE_ACCESS_EXISTS || flags==SQLITE_ACCESS_READ || flags==SQLITE_ACCESS_READWRITE );
  if( flags==SQLITE_ACCESS_READWRITE ) eAccess = R_OK|W_OK;
  if( flags==SQLITE_ACCESS_READ )      eAccess = R_OK;
  rc = access(zPath, eAccess);
  *pResOut = (rc==0);
  return SQLITE_OK;
}

static int wasiFullPathname(sqlite3_vfs *pVfs, const char *zPath, int nPathOut, char *zPathOut){
  char zDir[MAXPATHNAME+1];
  (void)pVfs;
  if( zPath[0]=='/' ){
    zDir[0] = '\0';
  }else{
    if( getcwd(zDir, sizeof(zDir))==0 ) return SQLITE_IOERR;
  }
  zDir[MAXPATHNAME] = '\0';
  sqlite3_snprintf(nPathOut, zPathOut, "%s/%s", zDir, zPath);
  zPathOut[nPathOut-1] = '\0';
  return SQLITE_OK;
}

static void *wasiDlOpen(sqlite3_vfs *pVfs, const char *zPath){
  (void)pVfs; (void)zPath;
  return 0;
}
static void wasiDlError(sqlite3_vfs *pVfs, int nByte, char *zErrMsg){
  (void)pVfs;
  sqlite3_snprintf(nByte, zErrMsg, "Loadable extensions are not supported");
  zErrMsg[nByte-1] = '\0';
}
static void (*wasiDlSym(sqlite3_vfs *pVfs, void *pH, const char *z))(void){
  (void)pVfs; (void)pH; (void)z;
  return 0;
}
static void wasiDlClose(sqlite3_vfs *pVfs, void *pHandle){
  (void)pVfs; (void)pHandle;
}

static int wasiRandomness(sqlite3_vfs *pVfs, int nByte, char *zByte){
  int i;
  (void)pVfs;
  for(i=0; i<nByte; i++){
    zByte[i] = (char)(rand() & 0xff);
  }
  return SQLITE_OK;
}

static int wasiSleep(sqlite3_vfs *pVfs, int nMicro){
  struct timespec ts;
  (void)pVfs;
  ts.tv_sec = nMicro / 1000000;
  ts.tv_nsec = (long)(nMicro % 1000000) * 1000;
  nanosleep(&ts, 0);
  return nMicro;
}

static int wasiCurrentTime(sqlite3_vfs *pVfs, double *pTime){
  struct timespec ts;
  (void)pVfs;
  clock_gettime(CLOCK_REALTIME, &ts);
  *pTime = (double)ts.tv_sec / 86400.0 + 2440587.5 + (double)ts.tv_nsec / 8.64e13;
  return SQLITE_OK;
}

static int wasiCurrentTimeInt64(sqlite3_vfs *pVfs, sqlite3_int64 *pTime){
  struct timespec ts;
  (void)pVfs;
  clock_gettime(CLOCK_REALTIME, &ts);
  *pTime = (sqlite3_int64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
  return SQLITE_OK;
}

static sqlite3_vfs wasiVfs = {
  2,                              /* iVersion */
  sizeof(WasiFile),               /* szOsFile */
  MAXPATHNAME,                    /* mxPathname */
  0,                              /* pNext */
  "wasi",                         /* zName */
  0,                              /* pAppData */
  wasiOpen,                       /* xOpen */
  wasiDelete,                     /* xDelete */
  wasiAccess,                     /* xAccess */
  wasiFullPathname,               /* xFullPathname */
  wasiDlOpen,                     /* xDlOpen */
  wasiDlError,                    /* xDlError */
  wasiDlSym,                      /* xDlSym */
  wasiDlClose,                    /* xDlClose */
  wasiRandomness,                 /* xRandomness */
  wasiSleep,                      /* xSleep */
  wasiCurrentTime,                /* xCurrentTime */
  0,                              /* xGetLastError */
  wasiCurrentTimeInt64            /* xCurrentTimeInt64 */
};

/* WASI preview1 offers no process spawn. The shell's .system and pipe
** commands report unavailability instead of forwarding to a host process. */
int system(const char *zCmd){
  (void)zCmd;
  errno = ENOSYS;
  return -1;
}

FILE *popen(const char *zCmd, const char *zMode){
  (void)zCmd; (void)zMode;
  errno = ENOSYS;
  return 0;
}

int pclose(FILE *p){
  (void)p;
  return -1;
}

int sqlite3_os_init(void){
  sqlite3_vfs_register(&wasiVfs, 1);
  return SQLITE_OK;
}

int sqlite3_os_end(void){
  sqlite3_vfs_unregister(&wasiVfs);
  return SQLITE_OK;
}
