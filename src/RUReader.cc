#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <dirent.h>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include <TNamed.h>
#include <TVectorD.h>

#include "RUReader.h"
#include "Utils.h"

namespace {

  // Bits of the "Extras" field of the PHA energy word. The two families
  // number them differently:
  //
  //   x725/x730 (UM5678 rev5 p.110): 0 lost event (memory full), 1 roll-over,
  //     3 fake, 4 input saturation, 5 lost trigger (every N), 6 total trigger
  //     (every N), 7 coincidence matched, 8 not matched, 9 pile-up,
  //     10 trapezoid saturation.
  //   x724/x781/x782 (UM6769 rev4 p.111): 0 dead time, 1 roll-over, 2 time
  //     tag reset, 3 fake, 4 input saturation, 5 lost trigger (every N),
  //     6 total trigger (every N), 10 pile-up, 11 saturation protection time.
  const uint32_t kPhaDeadTimeBit  = 0x01;  // bit[0] dead time / lost event before this one
  const uint32_t kPhaRollOverBit  = 0x02;  // bit[1] a roll-over happened before this event
  const uint32_t kPhaTTResetBit   = 0x04;  // bit[2] time stamp reset forced from S-IN (x724)
  const uint32_t kPhaFakeBit      = 0x08;  // bit[3] fake event marking a roll-over/reset
  const uint32_t kPhaSatuBit      = 0x10;  // bit[4] input saturation
  const uint32_t kPhaLostBit      = 0x20;  // bit[5] lost-trigger tag
  const uint32_t kPhaTotTrgBit    = 0x40;  // bit[6] total-trigger tag
  const uint32_t kPha725PileUpBit  = 0x200; // bit[9]  pile-up (x725/x730)
  const uint32_t kPha725TrapSatBit = 0x400; // bit[10] trapezoid saturation (x725/x730)
  const uint32_t kPha724PileUpBit  = 0x400; // bit[10] pile-up (x724/x781/x782)

  // The board announces every roll-over with a fake event carrying BOTH
  // FAKE_EVENT and ROLL_OVER (0x1n80[26] enables it; Time Stamp = 0, Energy = 0,
  // PU = 1). ROLL_OVER alone is not that marker — it is also set on ordinary
  // events that follow a roll-over, so counting it alone badly overcounts on
  // busy channels.
  const uint32_t kPhaRollOverMarker = kPhaFakeBit | kPhaRollOverBit;

  // LOST_TRG and TOT_TRG are scalers, not per-event flags: the board raises them
  // once every N triggers, N = 1024 / 128 / 8192 per 0x1nA0[17:16]. A count of
  // set bits is therefore a count of N-trigger groups, not of lost events, and
  // has to be scaled by N before it means anything.

  // Bits of the PSD extra word when it carries the flags (extras modes 1 and 2,
  // UM4380 rev7 p.30).
  const uint32_t kPsdLostBit = 0x00001000; // bit 12, every N lost triggers (scaler)
  const uint32_t kPsdOverBit = 0x00004000; // bit 14, over-range: clipped in the gate
  const uint32_t kPsdTrigLostBit = 0x00008000; // bit 15, Trigger Lost before this event

  const int kMaxWrapMessages   = 20;
  const int kMaxHeaderWords    = 1024;     // sanity limit for the XDAQ header
  const uint64_t kMaxBufferWords = ( 1024ull * 1024 * 1024 ) / sizeof(uint32_t);

  bool FileSize( const std::string& path, uint64_t& size )
  {
    struct stat info;
    if( stat( path.c_str( ), &info ) != 0 ) return false;
    size = static_cast<uint64_t>( info.st_size );
    return true;
  }

}

uint64_t TimeUnitPicoseconds( TimeUnit unit )
{
  switch( unit ){
    case TimeUnit::Picosecond:  return 1ull;
    case TimeUnit::Nanosecond:  return 1000ull;
    case TimeUnit::Microsecond: return 1000000ull;
    case TimeUnit::Millisecond: return 1000000000ull;
    case TimeUnit::Second:      return 1000000000000ull;
    default:                    return 1ull;
  }
}

const char* TimeUnitName( TimeUnit unit )
{
  switch( unit ){
    case TimeUnit::Raw:         return "raw";
    case TimeUnit::Picosecond:  return "ps";
    case TimeUnit::Nanosecond:  return "ns";
    case TimeUnit::Microsecond: return "us";
    case TimeUnit::Millisecond: return "ms";
    case TimeUnit::Second:      return "s";
  }
  return "ps";
}

bool ParseTimeUnit( const std::string& text, TimeUnit& unit )
{
  if( text == "raw"                       ){ unit = TimeUnit::Raw;         return true; }
  if( text == "ps" || text == "picosecond"){ unit = TimeUnit::Picosecond;  return true; }
  if( text == "ns" || text == "nanosecond"){ unit = TimeUnit::Nanosecond;  return true; }
  if( text == "us" || text == "microsecond"){unit = TimeUnit::Microsecond; return true; }
  if( text == "ms" || text == "millisecond"){unit = TimeUnit::Millisecond; return true; }
  if( text == "s"  || text == "second"    ){ unit = TimeUnit::Second;      return true; }
  return false;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

RUReader::RUReader( std::map<int,std::string> name, bool ignoreFail, bool forceDual,
                    bool ignorePsdBoards, std::map<int,int> waveSelect )
  : fUserNames( name ),
    fIgnoreFail( ignoreFail ),
    fForceDual( forceDual ),
    fIgnorePsdBoards( ignorePsdBoards ),
    fWaveSelect( waveSelect )
{
  // The trace containers are allocated once and resized in place, so that the
  // decoding of a waveform does not allocate anything per event.
  fWave1     = new TArrayS( 0 );
  fWave2     = new TArrayS( 0 );
  fDigital11 = new TArrayS( 0 );
  fDigital12 = new TArrayS( 0 );
  fDigital21 = new TArrayS( 0 );
  fDigital22 = new TArrayS( 0 );

  if( fIgnoreFail )
    std::cout << "--ignore-fail found! RUReader will ignore board fails!" << std::endl;
  if( fForceDual )
    std::cout << "--force-dual-trace found! RUReader will create two waveforms in the TTree!" << std::endl;
  if( fIgnorePsdBoards )
    std::cout << "--ignore-psd-boards found! RUReader will not save data from PSD firmware boards to the TTree!" << std::endl;

  for( std::map<int,int>::const_iterator it = fWaveSelect.begin(); it != fWaveSelect.end(); ++it ){
    if( it->second == 1 || it->second == 2 ){
      std::cout << "Board " << it->first <<": will keep physical wave " << it->second 
                << " when only a single trace is written." << std::endl;
    }
    else{
      std::cerr << "WARNING: wave selection for board " << it->first
                << " must be 1 or 2, ignoring (" << it->second << " given)." << std::endl;
    }
  }
}

RUReader::~RUReader( )
{
  delete fWave1;
  delete fWave2;
  delete fDigital11;
  delete fDigital12;
  delete fDigital21;
  delete fDigital22;
}

// ---------------------------------------------------------------------------
// ROOT output
// ---------------------------------------------------------------------------

bool RUReader::InitializeROOT( )
{
  // The output of an earlier conversion goes away now, as it did when the file
  // was opened under its final name: a crash must not leave an old, complete
  // file looking like the result of this conversion.
  std::remove( fFileOutName.c_str( ) );

  const std::string partName = fFileOutName + ".part";
  fFileOut = new TFile( partName.c_str( ), "RECREATE" );
  if( !fFileOut || fFileOut->IsZombie( ) ){
    std::cerr << "ERROR: cannot create the output file '" << partName << "'." << std::endl;
    return false;
  }
  if( fCompressAlgo >= 0) fFileOut->SetCompressionAlgorithm( fCompressAlgo );
  if( fCompression >= 0 ) fFileOut->SetCompressionLevel( fCompression );

  fPartNames.assign( 1, partName );
  fFileNumber = 0;

  bool hasPHA = false;
  bool hasPSD = false;
  for( int b = 0; b < kMaxBoards; ++b ){
    if( !fBoards[b].present ) continue;
    if( fBoards[b].dppType == CAEN_DGTZ_DPPFirmware_PHA ) hasPHA = true;
    if( fBoards[b].dppType == CAEN_DGTZ_DPPFirmware_PSD ) hasPSD = true;
  }
  // A coincidence file has no XDAQ header: its boards come from the headers
  // of its parts, and decide the branches the same way.
  for( const auto& b : fCoincBoards ){
    if( b.second.psd ) hasPSD = true;
    else               hasPHA = true;
  }

  fTree = new TTree( "Data", "Unified DAQ Data" );

  // Branches common to PHA and PSD.
  fTree->Branch( "PU"       ,        &fPu,        "PU/O" );
  fTree->Branch( "SATU"     ,      &fSatu,      "SATU/O" );
  fTree->Branch( "LOST"     ,      &fLost,      "LOST/O" );
  if( hasPSD ){ 
    fTree->Branch( "TRIG_LOST", &fTrigLost, "TRIG_LOST/O");
  }
  fTree->Branch( "Board"    ,     &fBoard,     "Board/s" );
  fTree->Branch( "Channel"  ,   &fChannel,   "Channel/s" );
  fTree->Branch( "Timestamp", &fTimeStamp, "Timestamp/l" ); // CoMPASS spells it Timestamp
  fTree->Branch( "Flags"    ,    &fExtras,     "Flags/i" );
  fTree->Branch( "Extras2"  ,   &fExtras2,   "Extras2/i" );

  if( hasPHA )
    fTree->Branch( "Energy", &fEnergies, "Energy/s" );

  if( hasPSD ){
    fTree->Branch( "EnergyShort", &fQShort, "EnergyShort/s" );
    fTree->Branch( "EnergyLong" ,  &fQLong,  "EnergyLong/s" );
  }

  // What only a coincidence file has: the event a hit belongs to, the
  // calibrated energy (NaN without calibration) and the gates it passed.
  if( fCoincidence ){
    fTree->Branch( "Event"    ,     &fEvent,     "Event/l" );
    fTree->Branch( "EnergyKeV", &fEnergyKeV, "EnergyKeV/F" );
    fTree->Branch( "Gates"    ,     &fGates,     "Gates/s" );
  }

  // Memory stays bounded by the baskets of one cluster: they are written out
  // every kAutoFlushBytes of compressed data. ROOT's own AutoSave is turned off
  // because it does not save the directory of the file (a killed conversion
  // then leaves a file that has to be recovered key by key); SaveCheckPoint
  // does it instead. SetMaxVirtualSize is left at the ROOT default: it only
  // limits the baskets kept in memory when READING, and 2 GB of them was never
  // what this program needed.
  fTree->SetAutoFlush( -kAutoFlushBytes );
  fTree->SetAutoSave( 0 );
  TTree::SetMaxTreeSize( kMaxTreeBytes );

  WriteRunInfo( );

  return true;
}

void RUReader::FillTree( )
{
  fTree->Fill( );

  // On a roll-over Fill has closed the full file and opened the next one.
  if( fTree->GetFileNumber( ) != fFileNumber ) StartNewFile( );

  // After the first flush GetAutoFlush is the cluster size in entries, and an
  // entry count that is a multiple of it means every basket has just been
  // written: the save then costs the tree header and nothing more.
  const Long64_t cluster = fTree->GetAutoFlush( );
  if( cluster > 0 && fTree->GetEntries( ) % cluster == 0 ) SaveCheckPoint( );
}

void RUReader::SaveCheckPoint( )
{
  // The first cluster is always saved, so that even a short conversion leaves
  // something readable; then once every kAutoSaveBytes.
  if( fCheckPoints > 0 && fTree->GetZipBytes( ) - fSavedZipBytes < kAutoSaveBytes ) return;

  fTree->AutoSave( "SaveSelf" );
  fSavedZipBytes = fTree->GetZipBytes( );
  ++fCheckPoints;
}

void RUReader::StartNewFile( )
{
  fFileNumber = fTree->GetFileNumber( );
  fFileOut    = fTree->GetCurrentFile( );
  fPartNames.push_back( fFileOut->GetName( ) );

  std::ostringstream msg;
  msg << "Output file larger than " << kMaxTreeBytes / 1073741824.0 << " GB, continuing in '"
      << fFileOut->GetName( ) << "' (renamed to '" << RollOverName( fFileOutName, fFileNumber )
      << "' at the end).";
  ReportLine( msg.str( ) );

  WriteRunInfo( );
}

std::string RUReader::RollOverName( const std::string& name, int number )
{
  const size_t slash = name.find_last_of( "/\\" );
  const size_t dot   = name.find_last_of( '.' );
  const std::string suffix = "_" + std::to_string( number );

  if( dot == std::string::npos || ( slash != std::string::npos && dot < slash ) )
    return name + suffix;
  return name.substr( 0, dot ) + suffix + name.substr( dot );
}

void RUReader::WriteRunInfo( )
{
  TFile* file = fTree->GetCurrentFile( );

  WriteMetadata( file );
  if( fCoincidence ) WriteCoincidenceHeaders( file );
  if( fUseRunContext ) fRunContext.Write( file );

  // The tree header goes in too, empty as it is, together with the directory
  // of the file: from here on the file opens without recovery.
  fTree->AutoSave( "SaveSelf" );
  fSavedZipBytes = fTree->GetZipBytes( );
  fCheckPoints   = 0;
}

// Metadata, so that the time stamps can be interpreted without guessing.
void RUReader::WriteMetadata( TDirectory* where ) const
{
  TVectorD startEpoch( 1 );
  startEpoch[0] = fStartTime;
  where->WriteTObject( &startEpoch, "StartEpoch", "Overwrite" );

  TNamed unit( "TimestampUnit", TimeUnitName( fTimeUnit ) );
  where->WriteTObject( &unit, nullptr, "Overwrite" );

  std::ostringstream boards;
  // Coincidence files: "<id>:<name>:<PHA|PSD>:<channels seen>:1ps;", the
  // times being in ps already.
  for( const auto& b : fCoincBoards ){
    int channels = 0;
    for( const auto& h : fCoincHits )
      if( h.first.first == b.first && h.first.second + 1 > channels ) channels = h.first.second + 1;
    boards << b.first << ":" << b.second.name << ":" << ( b.second.psd ? "PSD" : "PHA" ) << ":"
           << channels << ":1ps;";
  }
  for( int b = 0; b < kMaxBoards; ++b ){
    if( !fBoards[b].present ) continue;
    boards << b << ":" << fBoards[b].name << ":"
           << ( fBoards[b].dppType == CAEN_DGTZ_DPPFirmware_PHA ? "PHA" : "PSD" ) << ":"
           << fBoards[b].channels << ":" << fBoards[b].psPerTick << "ps;";
  }
  TNamed boardList( "Boards", boards.str( ).c_str( ) );
  where->WriteTObject( &boardList, nullptr, "Overwrite" );
}

void RUReader::InitializeWave( )
{
  if( fWaveInitialized ) return;

  fWaveDual = fForceDual;

  if( fTree->GetEntries( ) > 0 ){
    std::ostringstream msg;
    msg << "WARNING: the first " << fTree->GetEntries( ) << " event(s) carried no trace, "
        << "the waveform branches start later in the tree.";
    ReportLine( msg.str( ) );
  }

  if( fWaveDual ){
    fTree->Branch( "fWave1"     ,     &fWave1 );
    fTree->Branch( "fWave2"     ,     &fWave2 );
    fTree->Branch( "fDigital1_1", &fDigital11 );
    fTree->Branch( "fDigital1_2", &fDigital12 );
    fTree->Branch( "fDigital2_1", &fDigital21 );
    fTree->Branch( "fDigital2_2", &fDigital22 );
  }
  else{
    fTree->Branch( "fWave"    ,     &fWave1 );
    fTree->Branch( "fDigital1", &fDigital11 );
    fTree->Branch( "fDigital2", &fDigital21 );
  }

  fWaveInitialized = true;
}

// ---------------------------------------------------------------------------
// Board identification
// ---------------------------------------------------------------------------

// The XDAQ header carries the sampling period, the time tag period, the number
// of channels and the firmware type, which is enough to tell the board families
// apart. The -d option is still honoured and takes precedence.
std::string RUReader::GuessBoardName( uint32_t nsPerSample, uint32_t nsPerTimetag,
                                      uint32_t channels, CAEN_DGTZ_DPPFirmware_t dpp )
{
  (void)nsPerTimetag;

  if( nsPerSample >= 10 ) return "V1724";                     // 100 MS/s
  if( nsPerSample == 2  ) return "V1730";                     // 500 MS/s

  if( nsPerSample == 4 ){                                     // 250 MS/s
    if( channels > 8 )                          return "V1725";
    if( dpp == CAEN_DGTZ_DPPFirmware_PSD )      return "V1720";
    return "V1725";
  }

  return "";
}

// The LSB of the trigger time tag is a property of the board family: the
// counter always runs at the sampling clock of the digitizer. The "ns per time
// tag" field of the XDAQ header is not a usable source for it, a V1725 crate
// has been seen to declare 4 ns for its DPP-PSD boards and 16 ns for its
// DPP-PHA board although all four counters ticked at the same 4 ns.
// Returns 0 for a board type that is not listed here.
uint32_t RUReader::BoardTimeStampLsb( const std::string& name )
{
  if( name.find( "724" ) != std::string::npos ||
      name.find( "781" ) != std::string::npos ||
      name.find( "782" ) != std::string::npos ) return 10;   // 100 MS/s
  if( name.find( "725" ) != std::string::npos ) return 4;    // 250 MS/s
  if( name.find( "730" ) != std::string::npos ) return 2;    // 500 MS/s
  if( name.find( "720" ) != std::string::npos ) return 4;    // 250 MS/s

  return 0;
}

std::string RUReader::ModelFromRunDirectory( const std::string& directory, uint32_t id )
{
  DIR* dir = opendir( directory.c_str( ) );
  if( !dir ) return "";
  const std::string suffix = "_" + std::to_string( id ) + ".json";
  std::string found;
  int matches = 0;
  for( dirent* entry = readdir( dir ); entry; entry = readdir( dir ) ){
    const std::string name = entry->d_name;
    if( name.size( ) <= suffix.size( ) ||
        name.compare( name.size( ) - suffix.size( ), suffix.size( ), suffix ) != 0 ) continue;
    const std::string model = name.substr( 0, name.size( ) - suffix.size( ) );
    // A CAEN model: letters then four digits (V1725S, DT5730SB, VX1724, N6725).
    bool digits = false;
    for( size_t i = 0; i + 4 <= model.size( ); ++i )
      if( std::isdigit( (unsigned char)model[i] ) && std::isdigit( (unsigned char)model[i+1] ) &&
          std::isdigit( (unsigned char)model[i+2] ) && std::isdigit( (unsigned char)model[i+3] ) ) digits = true;
    if( !digits ) continue;
    found = model;
    ++matches;
  }
  closedir( dir );
  return matches == 1 ? found : "";
}

bool RUReader::DecodeBoardInfo( uint32_t boardInfo, int index )
{
  const uint32_t nsPerSample  =   boardInfo         & 0x3F;
  const uint32_t nsPerTimetag = ( boardInfo >>  6 ) & 0x3F;
  const uint32_t dppVersion   = ( boardInfo >> 12 ) & 0x0F;
  const uint32_t channels     = ( boardInfo >> 16 ) & 0xFF;
  const uint32_t boardRegId   = ( boardInfo >> 24 ) & 0xFF;

  if( boardRegId < kMaxBoards && fBoards[boardRegId].present ){
    std::cerr << "ERROR: the header describes board id " << boardRegId
              << " more than once." << std::endl;
    return false;
  }

  if( boardRegId >= kMaxBoards ){
    std::cerr << "ERROR: board " << index << " of the header declares id " << boardRegId
              << ", but the aggregate header can only address ids 0-" << kMaxBoards - 1
              << "." << std::endl;
    return false;
  }

  BoardInfo info;
  info.present      = true;
  info.channels     = channels;
  info.nsPerSample  = nsPerSample;
  info.nsPerTimetag = nsPerTimetag;

  switch( dppVersion ){
    case 0: info.dppType = CAEN_DGTZ_DPPFirmware_PHA; break;
    case 1: info.dppType = CAEN_DGTZ_DPPFirmware_PSD; break;
    default:
      std::cerr << "ERROR: board " << boardRegId << " declares the unknown DPP version "
                << dppVersion << " (only 0=PHA and 1=PSD are supported)." << std::endl;
      return false;
  }

  if( channels == 0 || channels > kMaxChannels ){
    std::cerr << "ERROR: board " << boardRegId << " declares " << channels
              << " channels, which is outside the supported range 1-" << kMaxChannels
              << "." << std::endl;
    return false;
  }

  // Name: the command line wins, otherwise it is derived from the header.
  std::map<int,std::string>::const_iterator user = fUserNames.find( static_cast<int>( boardRegId ) );
  if( user != fUserNames.end( ) ){
    info.name         = user->second;
    info.nameFromUser = true;
  }
  else{
    // The header cannot tell an x720 from an 8-channel x725 (both 4 ns):
    // the model WebDAQ saved with the run decides when it is there.
    if( fUseRunContext ) info.name = ModelFromRunDirectory( fRunContextDir, boardRegId );
    info.nameFromRun = !info.name.empty( );
    if( info.name.empty( ) )
      info.name = GuessBoardName( nsPerSample, nsPerTimetag, channels, info.dppType );
    if( info.name.empty( ) ){
      std::cerr << "ERROR: cannot identify board " << boardRegId << " from the header "
                << "(sampling period " << nsPerSample << " ns, " << channels
                << " channels). Please specify it explicitly with -d <name> " << boardRegId
                << "." << std::endl;
      return false;
    }
  }

  // Time stamp unit. The board family is authoritative, see BoardTimeStampLsb;
  // the header is only a fallback for a board type that is not known here.
  uint32_t nsPerTick = BoardTimeStampLsb( info.name );

  if( nsPerTick == 0 ){
    nsPerTick = nsPerSample ? nsPerSample : nsPerTimetag;
    if( nsPerTick == 0 ) nsPerTick = 1;

    std::cerr << "WARNING: the time stamp LSB of board type '" << info.name << "' (id "
              << boardRegId << ") is not known, taking " << nsPerTick
              << " ns from the header. Check the time stamps of that board."
              << std::endl;
  }
  else if( nsPerTimetag != 0 && nsPerTimetag != nsPerTick ){
    std::cerr << "NOTE: board " << boardRegId << " declares a time tag period of "
              << nsPerTimetag << " ns, but a " << info.name << " counts in steps of "
              << nsPerTick << " ns. Using " << nsPerTick << " ns." << std::endl;
  }

  info.psPerTick = static_cast<uint64_t>( nsPerTick ) * 1000ull;

  DataFrame frame( info.dppType, info.name );
  frame.Build( );
  if( !frame.IsSupported( ) ){
    std::cerr << "ERROR: board type '" << info.name << "' (id " << boardRegId
              << ") is not supported by the data format builders." << std::endl;
    return false;
  }

  fBoards[boardRegId] = info;
  fFrames[boardRegId] = frame;
  ++fNumBoards;

  return true;
}

void RUReader::PrintBoardTable( ) const
{
  std::cout << std::endl;
  std::cout << "-------------------- XDAQ Header --------------------" << std::endl;
  std::cout << "Number of boards: " << fNumBoards << std::endl;

  for( int b = 0; b < kMaxBoards; ++b ){
    const BoardInfo& info = fBoards[b];
    if( !info.present ) continue;

    std::cout << "Board " << b << ": " << info.name
              << ( info.nameFromUser ? " (from -d)" : info.nameFromRun ? " (from the run directory)" : " (from header)" )
              << " with " << info.channels << " channels, firmware "
              << ( info.dppType == CAEN_DGTZ_DPPFirmware_PHA ? "PHA" : "PSD" ) << std::endl;
    std::cout << "  - ns per sample:  " << info.nsPerSample << std::endl;
    std::cout << "  - ns per timetag: " << info.nsPerTimetag << std::endl;
    std::cout << "  - time stamp LSB: " << info.psPerTick / 1000.0 << " ns" << std::endl;
  }

  std::cout << "Acquisition start time (epoch): " << fStartTime << std::endl;
  std::cout << "Time stamp written as:          " << TimeUnitName( fTimeUnit ) << std::endl;
  std::cout << "-----------------------------------------------------" << std::endl;
  std::cout << std::endl;
}

// ---------------------------------------------------------------------------
// File header
// ---------------------------------------------------------------------------

// Only the first file of a run carries the XDAQ header, the following ones
// start directly with the board aggregates. This decides where the data of
// such a continuation file begins.
bool RUReader::LocateData( std::ifstream& input, const std::string& fileName,
                           uint64_t fileLength, uint64_t& dataOffset )
{
  dataOffset = 0;

  if( fileLength < sizeof(uint32_t) ){
    std::cerr << "ERROR: '" << fileName << "' is too short to contain any data." << std::endl;
    return false;
  }

  uint32_t first = 0;
  input.seekg( 0, std::ios::beg );
  input.read( reinterpret_cast<char*>( &first ), sizeof(uint32_t) );
  input.clear( );

  // The expected case: the file starts with a board aggregate.
  if( ( first >> 28 ) == 0xA ) return true;

  // Otherwise the writer repeated the header, so parse and skip it. The board
  // descriptions of the first file stay in use.
  std::cerr << "\nNOTE: '" << fileName << "' does not start with a board aggregate, "
            << "assuming it repeats the XDAQ header." << std::endl;

  if( fileLength < 6 * sizeof(uint32_t) || first < 6 ||
      first > kMaxHeaderWords || static_cast<uint64_t>( first ) * sizeof(uint32_t) > fileLength ){
    std::cerr << "ERROR: '" << fileName << "' starts neither with a board aggregate nor "
              << "with a usable header (first word 0x" << std::hex << first << std::dec
              << ")." << std::endl;
    return false;
  }

  dataOffset = static_cast<uint64_t>( first ) * sizeof(uint32_t);
  return true;
}

bool RUReader::ReadHeader( std::ifstream& input, const std::string& fileName,
                           uint64_t fileLength, uint64_t& dataOffset )
{
  dataOffset = 0;

  if( fileLength < 6 * sizeof(uint32_t) ){
    std::cerr << "ERROR: '" << fileName << "' is too short to contain an XDAQ header."
              << std::endl;
    return false;
  }

  uint32_t hSize = 0;
  input.seekg( 0, std::ios::beg );
  input.read( reinterpret_cast<char*>( &hSize ), sizeof(uint32_t) );
  if( !input ){
    std::cerr << "ERROR: cannot read the header size of '" << fileName << "'." << std::endl;
    return false;
  }

  if( hSize < 6 || hSize > kMaxHeaderWords ||
      static_cast<uint64_t>( hSize ) * sizeof(uint32_t) > fileLength ){
    std::cerr << "ERROR: '" << fileName << "' declares an implausible header size of "
              << hSize << " words. The file does not look like a LunaDAQ .caendat file."
              << std::endl;
    return false;
  }

  std::vector<uint32_t> header( hSize, 0 );
  input.seekg( 0, std::ios::beg );
  input.read( reinterpret_cast<char*>( header.data( ) ), hSize * sizeof(uint32_t) );
  if( static_cast<uint64_t>( input.gcount( ) ) != hSize * sizeof(uint32_t) ){
    std::cerr << "ERROR: the header of '" << fileName << "' is truncated." << std::endl;
    return false;
  }
  input.clear( );

  const uint32_t nboards = header[2];
  dataOffset = static_cast<uint64_t>( hSize ) * sizeof(uint32_t);

  if( nboards == 0 ){
    std::cerr << "ERROR: the header of '" << fileName << "' declares no board. "
              << "Without board descriptions the aggregates cannot be decoded." << std::endl;
    return false;
  }

  if( nboards > kMaxBoards || hSize < 6 + nboards ){
    std::cerr << "ERROR: the header of '" << fileName << "' declares " << nboards
              << " boards, which does not fit in a header of " << hSize << " words."
              << std::endl;
    return false;
  }

  fStartTime = header[5];

  for( uint32_t i = 0; i < nboards; ++i )
    if( !DecodeBoardInfo( header[6+i], static_cast<int>( i ) ) ) return false;

  if( fNumBoards == 0 ){
    std::cerr << "ERROR: no usable board description found in '" << fileName << "'."
              << std::endl;
    return false;
  }

  PrintBoardTable( );

  return InitializeROOT( );
}

// ---------------------------------------------------------------------------
// Board aggregate header
// ---------------------------------------------------------------------------

void RUReader::UnpackHeader( const uint32_t* buffer, uint32_t offset,
                             uint32_t& aggLength, uint32_t& board,
                             std::bitset<8>& channelMask )
{
  aggLength   =   buffer[offset]   & 0x0FFFFFFF;
  board       = ( buffer[offset+1] & 0xF8000000 ) >> 27;
  channelMask =   buffer[offset+1] & 0xFF;

  const bool     boardFail        = ( buffer[offset+1] >> 26 ) & 0x1;
  const uint32_t aggregateCounter =   buffer[offset+2] & 0x7FFFFF;
  const uint32_t aggregateTimeTag =   buffer[offset+3];

  if( boardFail ){
    ++fStats.failedBoards;

    if( !fIgnoreFail ){
      std::ostringstream msg;
      msg << "\n*** WARNING: Board with ID " << board << " has failed! ***\n"
          << "Time stamps of following events might be misleading.";
      ReportLine( msg.str( ) );

      // Only ask when there is somebody to answer, so that batch conversions
      // never block on a board failure.
      if( isatty( fileno( stdin ) ) ){
        std::cout << "Do you want to continue? (y/n): ";
        char choice = 'n';
        std::cin >> choice;

        if( choice == 'y' || choice == 'Y' ){
          fIgnoreFail = true;
          std::cout << "Continuing with ignore_fail set. Future failures will be ignored."
                    << std::endl << std::endl;
        }
        else{
          std::cout << "Conversion stopped by user." << std::endl;
          this->Write( );
          exit( 1 );
        }
      }
      else{
        fIgnoreFail = true;
        ReportLine( "stdin is not a terminal, continuing as if --ignore-fail had been given." );
      }
    }
  }

  if( fVerbose > 1 ){
    std::ostringstream msg;
    msg << "Aggregate Length: " << aggLength << ", Board: " << board
        << ", Channel Mask: " << channelMask.to_string( )
        << ", Counter: " << aggregateCounter << ", Time Tag: " << aggregateTimeTag;
    ReportLine( msg.str( ) );
  }
}

// ---------------------------------------------------------------------------
// Time stamp reconstruction
// ---------------------------------------------------------------------------

// The epoch of an event on a channel whose board marks its roll-overs. Between
// two markers there is exactly one turn of the counter, however long the channel
// has been silent, so the position of the marker in the stream decides and not
// the distance to the previous event. Only within about 1 ms of a wrap may an
// event and the marker have swapped places.
uint64_t RUReader::PlaceWithMarkers( ChannelState& state, uint64_t raw, uint64_t range, bool marker )
{
  const uint64_t slack = range >> 13;
  const uint64_t start = state.epoch * range;
  // Nothing later than the first instants of this epoch has been seen yet.
  const bool justStarted = state.reference < start + slack;

  if( marker ){
    ++state.rollOverMarkers;
    state.trustMarkers = true;
    // Late: an event of the new epoch overtook this marker and opened it.
    const bool late = state.epochInferred && justStarted;
    state.epochInferred = false;
    if( !late ){
      ++state.epoch;
      ++fStats.timeStampWraps;
    }
    return state.epoch;
  }

  // A straggler from just before the wrap.
  if( state.epoch > 0 && justStarted && raw > range - slack ) return state.epoch - 1;

  // Back in time by more than half a turn: the marker of this wrap was lost, or
  // follows this event.
  if( start + raw + range / 2 < state.reference ){
    ++state.epoch;
    state.epochInferred = true;
    ++state.softwareWraps;
    ++fStats.timeStampWraps;
  }
  return state.epoch;
}

uint64_t RUReader::BuildTimeStamp( uint32_t board, uint32_t channel, uint64_t rawTS,
                                   uint32_t extendedTS, int extendedBits,
                                   bool rollOverMarker, uint16_t fineTS, int fineBits )
{
  const DataLayout& layout = fFrames[board].Layout( );
  ChannelState& state = fChannels[board][channel];

  const bool hasExtended = extendedBits > 0;

  uint64_t raw   = rawTS;
  int      width = layout.tsBits;

  if( hasExtended ){
    raw   = ( static_cast<uint64_t>( extendedTS ) << layout.tsBits ) | rawTS;
    width = layout.tsBits + extendedBits;
  }

  // A counter of `width` bits restarts from zero every `range` counts.
  const uint64_t range = ( width >= 64 ) ? 0 : ( 1ull << width );

  // The boards do not sort their output: an event from just before a wrap can
  // arrive just after one. So "the time stamp went backwards by more than half
  // the range, therefore the counter reset" — comparing against the PREVIOUS
  // event — invents resets that never happened, and each invented one adds a
  // whole `range` to every later event of that channel for good. One straggler
  // used to turn a 95 s run into a 105 s one.
  //
  // Three things can be known about the wrap count, in order of authority:
  //
  //   1. the extended time stamp. It holds the bits above the time tag, so it
  //      has counted every roll-over of the time tag already. The markers below
  //      announce those same roll-overs: counting them too would add a whole
  //      47 bit range (6.5 days on a V1725) every 8.6 s. What is left is the
  //      end of the 47 bit counter itself, which nobody announces.
  //
  //   2. the board says so. DPP-PHA emits a fake event carrying
  //      FAKE_EVENT|ROLL_OVER at every wrap (0x1n80[26]). Without an extended
  //      time stamp that count is exact and survives gaps between events longer
  //      than the counter, see PlaceWithMarkers.
  //
  //   3. nobody says so. PSD firmware has no equivalent marker, and its time
  //      tag can also be reset from S-IN, so the wrap has to be inferred,
  //      anchored on the running reference below rather than on the previous
  //      event, which is what makes it immune to the reordering: the event is
  //      placed in whichever epoch puts it CLOSEST to where the channel already
  //      is. A straggler then lands one epoch back, exactly where it belongs,
  //      instead of dragging the channel with it.

  if( hasExtended ) rollOverMarker = false;

  uint64_t full = raw;

  if( rollOverMarker || state.trustMarkers ){
    full = raw + PlaceWithMarkers( state, raw, range, rollOverMarker ) * range;

    if( rollOverMarker && fWrapMessages < kMaxWrapMessages ){
      ++fWrapMessages;
      std::ostringstream msg;
      msg << "*** Time stamp roll-over on board " << board << " channel " << channel
          << " (" << width << " bit counter, roll-over #" << state.rollOverMarkers
          << ", reported by the board). The missing " << width << " bits are added back.";
      if( fWrapMessages == kMaxWrapMessages )
        msg << "\n*** Further roll-overs are only counted, see the final statistics.";
      ReportLine( msg.str( ) );
    }
  }
  else if( range != 0 ){
    // Candidate epochs: one back (a straggler from before the last wrap), the
    // current one and one forward. A straggler is always nearer the epoch it
    // came from than the next one, so only a genuine wrap selects `epoch + 1`.
    const uint64_t highest = state.epoch + 1;
    const uint64_t lowest  = ( state.epoch > 0 ) ? state.epoch - 1 : 0;

    uint64_t bestEpoch = state.epoch;
    uint64_t bestDist  = UINT64_MAX;
    for( uint64_t cand = lowest; cand <= highest; ++cand ){
      const uint64_t candFull = raw + cand * range;
      const uint64_t dist = ( candFull > state.reference ) ? candFull - state.reference
                                                           : state.reference - candFull;
      if( !state.seen || dist < bestDist ){ bestDist = dist; bestEpoch = cand; }
      if( !state.seen ) break;   // nothing to compare against yet
    }

    if( bestEpoch > state.epoch ){
      // A wrap nobody announced (or whose marker follows this event).
      state.epoch = bestEpoch;
      state.epochInferred = true;
      ++state.softwareWraps;
      ++fStats.timeStampWraps;

      if( fWrapMessages < kMaxWrapMessages ){
        ++fWrapMessages;
        std::ostringstream msg;
        msg << "*** Time stamp reset on board " << board << " channel " << channel
            << " (" << width << " bit counter, reset #" << state.epoch
            << ", inferred: "
            << ( hasExtended ? "the extended time stamp ran out"
                             : "this board reports no roll-over" ) << "). "
            << "The missing " << width << " bits are added back.";
        if( fWrapMessages == kMaxWrapMessages )
          msg << "\n*** Further resets are only counted, see the final statistics.";
        ReportLine( msg.str( ) );
      }
    }

    full = raw + bestEpoch * range;
  }

  // An event arriving before the one ahead of it is normal — the boards do not
  // sort their output — so it is placed and otherwise ignored.
  state.lastRaw   = raw;
  state.seen      = true;
  // The anchor only ever moves forward, so a straggler cannot pull it back and
  // make the next in-order event look like a fresh wrap.
  if( full > state.reference ) state.reference = full;

  if( fTimeUnit == TimeUnit::Raw ) return full;

  const uint64_t psPerTick = fBoards[board].psPerTick;
  uint64_t picoseconds = full * psPerTick;
  if( fineBits > 0 )
    picoseconds += ( static_cast<uint64_t>( fineTS ) * psPerTick ) >> fineBits;

  return picoseconds / TimeUnitPicoseconds( fTimeUnit );
}

// ---------------------------------------------------------------------------
// DPP-PHA
// ---------------------------------------------------------------------------

void RUReader::UnpackPHA( const uint32_t* buffer, uint32_t board, std::bitset<8> channelMask,
                          uint32_t offset, uint32_t aggLength )
{
  DataFrame& frame = fFrames[board];

  // On 16 channel boards the channel mask addresses couples, the channel inside
  // the couple is encoded in the time stamp word.
  uint8_t couples[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
  int nCouples = 0;
  for( int bit = 0; bit < 8; ++bit )
    if( channelMask.test( bit ) ) couples[nCouples++] = static_cast<uint8_t>( bit );

  const uint32_t aggEnd = offset + aggLength;
  uint32_t pos = offset + kAggHeaderWords;

  for( int cpl = 0; cpl < nCouples; ++cpl ){

    if( pos + 2 > aggEnd ){ ++fStats.corruptedBuffers; return; }

    const uint32_t coupleSize = ExtractBits( buffer[pos], frame.SizeFormat( ) );
    frame.SetDataFormat( buffer[pos+1] );
    const DataLayout& layout = frame.Layout( );

    // The channel aggregates are chained: once one of them is inconsistent the
    // position of the next one is unknown and the rest of the board aggregate
    // has to be dropped.
    if( coupleSize < 2 || pos + coupleSize > aggEnd || layout.evtSize == 0 ){
      ++fStats.corruptedBuffers;
      return;
    }

    const uint32_t nEvents = ( coupleSize - 2 ) / layout.evtSize;
    const uint32_t base    = pos + 2;

    for( uint32_t evt = 0; evt < nEvents; ++evt ){

      const uint32_t ev = base + evt * layout.evtSize;

      // The event is [time stamp] [trace] [extras] [energy], each part only
      // when the format word enables it. A board whose Board Configuration
      // leaves out the time stamp or the energy sends the trace alone, and its
      // samples must not be read as either.
      const uint32_t timeWord   = layout.hasTS     ? buffer[ev] : 0;
      const uint32_t energyWord = layout.hasEnergy ? buffer[ev + layout.evtSize - 1] : 0;
      const uint32_t extrasPos  = ev + layout.evtSize - 1 - ( layout.hasEnergy ? 1 : 0 );
      if( !layout.hasTS     ) ++fStats.noTimeStampEvents;
      if( !layout.hasEnergy ) ++fStats.noEnergyEvents;

      const uint64_t rawTS  = ExtractBits( timeWord, layout.fmtTS );
      const uint32_t extras = ExtractBits( energyWord, layout.fmtExtras );

      uint32_t channel = couples[cpl];
      // Without a time stamp word the odd/even bit is unknown: the even channel.
      if( layout.hasChannelBit ) channel = ( ( timeWord >> 31 ) & 0x1 ) + couples[cpl] * 2;

      if( channel >= kMaxChannels ){ ++fStats.droppedEvents; continue; }

      const bool pu     = ( energyWord >> 15 ) & 0x1;
      const bool lost   = ( extras & kPhaLostBit ) != 0;
      const bool dead   = ( extras & kPhaDeadTimeBit ) != 0;
      bool satu, pileUp;
      if( layout.phaFlags == 2 ){
        // x724: PU is set for pile-up AND saturation; the legacy firmware marks
        // saturation with PU and a full-scale energy only.
        satu   = ( extras & kPhaSatuBit ) != 0 || ( pu && ( energyWord & 0x7FFF ) == 0x7FFF );
        pileUp = ( extras & kPha724PileUpBit ) != 0 || ( pu && !satu );
      }
      else{
        // x725/x730: the input stage or the trapezoid saturated. Bit 7 is the
        // coincidence match, not a saturation.
        satu   = ( extras & ( kPhaSatuBit | kPha725TrapSatBit ) ) != 0;
        pileUp = pu || ( extras & kPha725PileUpBit ) != 0;
      }

      // Only the board's own fake event marks a roll-over. ROLL_OVER on its own
      // rides along on ordinary events that merely follow one, and TT_RESET
      // marks an external reset from S-IN, which the fake event also carries.
      // A reset before anything else on the channel is the start of the run.
      const bool started  = fChannels[board][channel].seen;
      const bool rollOverMarker =
          ( extras & kPhaRollOverMarker ) == kPhaRollOverMarker ||
          ( started && ( extras & ( kPhaFakeBit | kPhaTTResetBit ) ) == ( kPhaFakeBit | kPhaTTResetBit ) );
      if( dead ) ++fStats.deadTimeEvents;

      uint32_t extras2      = 0;
      uint32_t extendedTS   = 0;
      int      extendedBits = 0;
      uint16_t fineTS       = 0;
      int      fineBits     = 0;

      if( layout.hasExtras ){
        extras2 = buffer[extrasPos];

        switch( layout.extrasMode ){
          case 0:  // extended time stamp [31:16], baseline*4 [15:0]
            extendedTS   = extras2 >> 16;
            extendedBits = 16;
            break;
          case 2:  // extended time stamp [31:16], reserved [15:10], fine TS [9:0]
            extendedTS   = extras2 >> 16;
            extendedBits = 16;
            fineTS       = extras2 & 0x3FF;
            fineBits     = 10;
            break;
          default: // 1, 3, and 7 reserved, 4 and 5 carry counters, not a time stamp. 6 is NOT DEFINED in the CAEN manual, even the latest rev 5
            break;
        }
      }

      fPu        = pileUp;
      fSatu      = satu;
      fLost      = lost;
      fBoard     = static_cast<uint16_t>( board );
      fChannel   = static_cast<uint16_t>( channel );
      fEnergies  = static_cast<uint16_t>( energyWord & 0x7FFF );
      fExtras    = extras;
      fExtras2   = extras2;
      fQShort    = 0;
      fQLong     = 0;
      // Without a time stamp word there is nothing to rebuild, and feeding a
      // 0 to the roll-over tracking would only invent wraps.
      fTimeStamp = layout.hasTS ? BuildTimeStamp( board, channel, rawTS, extendedTS, extendedBits,
                                                  rollOverMarker, fineTS, fineBits )
                                : 0;

      if( layout.hasTrace ) UnpackWave( buffer, layout, ev + ( layout.hasTS ? 1 : 0 ), board );

      if( fVerbose > 1 ){
        std::ostringstream msg;
        msg << "PHA board " << board << " ch " << channel << " energy " << fEnergies
            << " ts " << fTimeStamp << " flags 0x" << std::hex << extras << std::dec;
        ReportLine( msg.str( ) );
      }

      FillTree( );

      ++fStats.totalEvents;
      if( extras & kPhaFakeBit ) ++fStats.fakeEvents;
      if( satu )                 ++fStats.saturatedEvents;
      if( lost )                 ++fStats.lostTriggerTags;

      ChannelState& state = fChannels[board][channel];
      ++state.events;
      state.lastStamp = fTimeStamp;
      if( fTimeStamp > state.maxStamp ) state.maxStamp = fTimeStamp;
    }

    pos += coupleSize;
  }
}

// ---------------------------------------------------------------------------
// DPP-PSD
// ---------------------------------------------------------------------------

void RUReader::UnpackPSD( const uint32_t* buffer, uint32_t board, std::bitset<8> channelMask,
                          uint32_t offset, uint32_t aggLength )
{
  DataFrame& frame = fFrames[board];

  uint8_t couples[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
  int nCouples = 0;
  for( int bit = 0; bit < 8; ++bit )
    if( channelMask.test( bit ) ) couples[nCouples++] = static_cast<uint8_t>( bit );

  const uint32_t aggEnd = offset + aggLength;
  uint32_t pos = offset + kAggHeaderWords;

  for( int cpl = 0; cpl < nCouples; ++cpl ){

    if( pos + 2 > aggEnd ){ ++fStats.corruptedBuffers; return; }

    const uint32_t coupleSize = ExtractBits( buffer[pos], frame.SizeFormat( ) );
    frame.SetDataFormat( buffer[pos+1] );
    const DataLayout& layout = frame.Layout( );

    if( coupleSize < 2 || pos + coupleSize > aggEnd || layout.evtSize == 0 ){
      ++fStats.corruptedBuffers;
      return;
    }

    const uint32_t nEvents = ( coupleSize - 2 ) / layout.evtSize;
    const uint32_t base    = pos + 2;

    for( uint32_t evt = 0; evt < nEvents; ++evt ){

      const uint32_t ev = base + evt * layout.evtSize;

      // As for PHA: [time stamp] [trace] [extras] [charge], each part optional.
      const uint32_t timeWord   = layout.hasTS     ? buffer[ev] : 0;
      const uint32_t chargeWord = layout.hasCharge ? buffer[ev + layout.evtSize - 1] : 0;
      const uint32_t extrasPos  = ev + layout.evtSize - 1 - ( layout.hasCharge ? 1 : 0 );
      if( !layout.hasTS     ) ++fStats.noTimeStampEvents;
      if( !layout.hasCharge ) ++fStats.noEnergyEvents;

      const uint64_t rawTS = ExtractBits( timeWord, layout.fmtTS );

      uint32_t channel = couples[cpl];
      // Without a time stamp word the odd/even bit is unknown: the even channel.
      if( layout.hasChannelBit ) channel = ( ( timeWord >> 31 ) & 0x1 ) + couples[cpl] * 2;

      if( channel >= kMaxChannels ){ ++fStats.droppedEvents; continue; }

      const bool     pileUp = ( chargeWord >> 15 ) & 0x1;
      const uint16_t qshort = chargeWord & 0x7FFF;
      const uint16_t qlong  = static_cast<uint16_t>( chargeWord >> 16 );

      uint32_t extras2      = 0;
      uint32_t flags        = 0;
      uint32_t extendedTS   = 0;
      int      extendedBits = 0;
      bool     over         = false;
      bool     lost         = false;
      bool     trigLost     = false;
      uint16_t fineTS       = 0;
      int      fineBits     = 0;

      if( layout.hasExtras ){
        extras2 = buffer[extrasPos];

        if( layout.extrasConfig ){
          switch( layout.extrasMode ){
            case 0:  // extended time stamp [31:16], baseline*4 [15:0]
              extendedTS   = extras2 >> 16;
              extendedBits = 16;
              break;
            case 1:  // extended time stamp [31:16], flags [15:0]
              extendedTS   = extras2 >> 16;
              extendedBits = 16;
              flags        = extras2 & 0xFFFF;
              over         = ( extras2 & kPsdOverBit ) != 0;
              lost         = ( extras2 & kPsdLostBit ) != 0;
              trigLost     = ( extras2 & kPsdTrigLostBit ) != 0;
              break;
            case 2:  // extended time stamp [31:16], flags [15:10], fine TS [9:0]
              extendedTS   = extras2 >> 16;
              extendedBits = 16;
              flags        = ( extras2 >> 10 ) & 0x3F;
              over         = ( extras2 & kPsdOverBit ) != 0;
              lost         = ( extras2 & kPsdLostBit ) != 0;
              trigLost     = ( extras2 & kPsdTrigLostBit ) != 0;
              fineTS       = extras2 & 0x3FF;
              fineBits     = 10;
              break;
            default: // 4, 5 and 7 carry counters, not a time stamp
              break;
          }
        }
        else if( layout.extendedTSWord ){
          // x720 with EET (0x1n80 bit 7): [14:0] extended time stamp, [15]
          // memory full (UM4855 rev1 p.95).
          extendedTS   = extras2 & 0x7FFF;
          extendedBits = 15;
        }
        // x720 without EET: [11:0] baseline, [15] memory full. The time stamp
        // stays 32 bits; reading the baseline as time bits made it garbage.
      }

      // PUR is pile-up, or a pulse clipped in the gate when 0x1n84[24] is set.
      // Where the flags say it was clipped, it is not pile-up.
      fPu        = pileUp && !( ( layout.extrasMode == 1 || layout.extrasMode == 2 ) &&
                                layout.extrasConfig && layout.hasExtras && over );
      fSatu      = over;
      fLost      = lost;
      fTrigLost  = trigLost;
      fBoard     = static_cast<uint16_t>( board );
      fChannel   = static_cast<uint16_t>( channel );
      fQShort    = qshort;
      fQLong     = qlong;
      fEnergies  = 0;
      fExtras    = flags;
      fExtras2   = extras2;
      fTimeStamp = layout.hasTS ? BuildTimeStamp( board, channel, rawTS, extendedTS, extendedBits,
                                                  false, fineTS, fineBits )
                                : 0;

      if( layout.hasTrace ) UnpackWave( buffer, layout, ev + ( layout.hasTS ? 1 : 0 ), board );

      if( fVerbose > 1 ){
        std::ostringstream msg;
        msg << "PSD board " << board << " ch " << channel << " qshort " << qshort
            << " qlong " << qlong << " ts " << fTimeStamp;
        ReportLine( msg.str( ) );
      }

      FillTree( );

      ++fStats.totalEvents;

      ChannelState& state = fChannels[board][channel];
      ++state.events;
      state.lastStamp = fTimeStamp;
      if( fTimeStamp > state.maxStamp ) state.maxStamp = fTimeStamp;
    }

    pos += coupleSize;
  }
}

// ---------------------------------------------------------------------------
// Waveforms
// ---------------------------------------------------------------------------

int RUReader::PreferredWave( int board ) const
{
  std::map<int,int>::const_iterator it = fWaveSelect.find( board );
  if( it == fWaveSelect.end() || (it->second != 1 && it->second != 2 ) ) return 1;
  return it->second;
}

// pos is the first word of the trace, right after the time stamp word when
// there is one.
void RUReader::UnpackWave( const uint32_t* buffer, const DataLayout& layout, uint32_t pos, uint32_t board )
{
  if( !fWaveInitialized ) InitializeWave( );

  const int nWords = layout.numSamples / 2;   // two samples per 32 bit word
  if( nWords <= 0 ) return;

  const int sampleLo = layout.fmtSample.first;
  const int sampleHi = layout.fmtSample.second;
  const int dp1Lo    = layout.fmtDP1.first;
  const int dp1Hi    = layout.fmtDP1.second;
  const int dp2Lo    = layout.fmtDP2.first;
  const int dp2Hi    = layout.fmtDP2.second;

  if( layout.dualTrace && fWaveDual ){

    // Hardware carries two probes and both are being kept (--force-dual-trace).

    // TArrayS::Set() is a no-op when the size does not change, so a run with a
    // constant record length never reallocates.
    fWave1->Set( nWords );
    fWave2->Set( nWords );
    fDigital11->Set( nWords );
    fDigital12->Set( nWords );
    fDigital21->Set( nWords );
    fDigital22->Set( nWords );

    Short_t* w1 = fWave1->GetArray( );
    Short_t* w2 = fWave2->GetArray( );
    Short_t* d11 = fDigital11->GetArray( );
    Short_t* d12 = fDigital12->GetArray( );
    Short_t* d21 = fDigital21->GetArray( );
    Short_t* d22 = fDigital22->GetArray( );

    // x720 and DPP-PHA: trace 1 is the high half (DataLayout::dualSwap).
    const int t1 = layout.dualSwap ? 16 : 0;
    const int t2 = layout.dualSwap ? 0 : 16;
    for( int idx = 0; idx < nWords; ++idx ){
      const uint32_t word = buffer[pos + idx];
      w1[idx]  = static_cast<Short_t>( ExtractSample( word, sampleLo + t1, sampleHi + t1, layout.signed1 ) );
      w2[idx]  = static_cast<Short_t>( ExtractSample( word, sampleLo + t2, sampleHi + t2, layout.signed2 ) );
      d11[idx] = static_cast<Short_t>( ExtractBits( word, dp1Lo    + t1, dp1Hi    + t1 ) );
      d12[idx] = static_cast<Short_t>( ExtractBits( word, dp1Lo    + t2, dp1Hi    + t2 ) );
      d21[idx] = static_cast<Short_t>( ExtractBits( word, dp2Lo    + t1, dp2Hi    + t1 ) );
      d22[idx] = static_cast<Short_t>( ExtractBits( word, dp2Lo    + t2, dp2Hi    + t2 ) );
    }
  }
  else if ( layout.dualTrace ){

    // Hardware carries two probes but only one is being kept for this board.

    const int wave = PreferredWave( static_cast<int>( board ) );
    // Trace 1 is the high half where dualSwap, see above.
    const int shift = ( ( wave == 2 ) != layout.dualSwap ) ? 16 : 0;
    const bool isSigned = wave == 2 ? layout.signed2 : layout.signed1;

    fWave1->Set( nWords );
    fDigital11->Set( nWords );
    fDigital21->Set( nWords );
    fWave2->Set( 0 );
    fDigital12->Set( 0 );
    fDigital22->Set( 0 );

    Short_t* w1 = fWave1->GetArray();
    Short_t* d1 = fDigital11->GetArray();
    Short_t* d2 = fDigital21->GetArray();

    for( int idx = 0; idx < nWords; ++idx){
      const uint32_t word = buffer[pos + idx];
      w1[idx] = static_cast<Short_t>( ExtractSample( word, sampleLo + shift, sampleHi + shift, isSigned ) );
      // Both halves are the same time: a digital probe set in either is set
      // (a V1724G sets them in the low half).
      d1[idx] = static_cast<Short_t>( ExtractBits( word, dp1Lo, dp1Hi ) | ExtractBits( word, dp1Lo + 16, dp1Hi + 16 ) );
      d2[idx] = static_cast<Short_t>( ExtractBits( word, dp2Lo, dp2Hi ) | ExtractBits( word, dp2Lo + 16, dp2Hi + 16 ) );
    }

  }
  else{

    // Genuine single-trace hardware format: two consecutive samples packed per word.

    fWave1->Set( 2 * nWords );
    fDigital11->Set( 2 * nWords );
    fDigital21->Set( 2 * nWords );

    // The second set of containers stays allocated but empty, so that the
    // branches created by --force-dual-trace never write a null pointer.
    fWave2->Set( 0 );
    fDigital12->Set( 0 );
    fDigital22->Set( 0 );

    Short_t* w1 = fWave1->GetArray( );
    Short_t* d1 = fDigital11->GetArray( );
    Short_t* d2 = fDigital21->GetArray( );

    for( int idx = 0; idx < nWords; ++idx ){
      const uint32_t word = buffer[pos + idx];
      w1[2*idx]     = static_cast<Short_t>( ExtractSample( word, sampleLo     , sampleHi     , layout.signed1 ) );
      w1[2*idx + 1] = static_cast<Short_t>( ExtractSample( word, sampleLo + 16, sampleHi + 16, layout.signed1 ) );
      d1[2*idx]     = static_cast<Short_t>( ExtractBits( word, dp1Lo        , dp1Hi         ) );
      d1[2*idx + 1] = static_cast<Short_t>( ExtractBits( word, dp1Lo    + 16, dp1Hi    + 16 ) );
      d2[2*idx]     = static_cast<Short_t>( ExtractBits( word, dp2Lo        , dp2Hi         ) );
      d2[2*idx + 1] = static_cast<Short_t>( ExtractBits( word, dp2Lo    + 16, dp2Hi    + 16 ) );
    }
  }
}

// ---------------------------------------------------------------------------
// Data
// ---------------------------------------------------------------------------

bool RUReader::ReadData( std::ifstream& input, uint64_t startPos, uint64_t fileLength )
{
  if( fBuffer.size( ) != fBufferWords ) fBuffer.resize( fBufferWords );

  uint64_t pos = startPos;

  while( pos < fileLength ){

    input.seekg( static_cast<std::streamoff>( pos ), std::ios::beg );
    input.read( reinterpret_cast<char*>( fBuffer.data( ) ),
                static_cast<std::streamsize>( fBuffer.size( ) * sizeof(uint32_t) ) );

    const std::streamsize bytesRead = input.gcount( );
    input.clear( );                       // a short read at the end sets eofbit

    if( bytesRead <= 0 ) break;

    const uint32_t wordsAvail = static_cast<uint32_t>( bytesRead / sizeof(uint32_t) );
    const bool     lastChunk  = ( pos + static_cast<uint64_t>( bytesRead ) >= fileLength );

    uint32_t offset   = 0;
    uint32_t consumed = 0;

    while( offset + kAggHeaderWords <= wordsAvail ){

      // A board aggregate always starts with 1010 in the four highest bits.
      if( ( fBuffer[offset] >> 28 ) != 0xA ){
        ++offset;
        ++fStats.resyncWords;
        continue;
      }

      const uint32_t aggLength = fBuffer[offset] & 0x0FFFFFFF;

      if( aggLength < kAggHeaderWords ){
        ++offset;
        ++fStats.corruptedBuffers;
        continue;
      }

      if( offset + aggLength > wordsAvail ){
        // The aggregate is not fully contained in this chunk. Stop here and
        // read again from its first word instead of throwing the tail away.
        break;
      }

      uint32_t board = 0;
      uint32_t length = 0;
      std::bitset<8> channelMask;
      UnpackHeader( fBuffer.data( ), offset, length, board, channelMask );

      ++fStats.totalAggregates;

      if( board >= kMaxBoards || !fBoards[board].present ){
        ++fStats.unknownBoards;
        if( fStats.unknownBoards <= 5 ){
          std::ostringstream msg;
          msg << "WARNING: aggregate for board id " << board
              << ", which is not described in the file header. Skipping it.";
          ReportLine( msg.str( ) );
        }
      }
      else if( fBoards[board].dppType == CAEN_DGTZ_DPPFirmware_PHA ){
        UnpackPHA( fBuffer.data( ), board, channelMask, offset, aggLength );
      }
      else if( fBoards[board].dppType == CAEN_DGTZ_DPPFirmware_PSD ){
        if( !fIgnorePsdBoards )
          UnpackPSD( fBuffer.data( ), board, channelMask, offset, aggLength );
      }

      offset  += aggLength;
      consumed = offset;
    }

    if( consumed == 0 ){

      if( wordsAvail == fBuffer.size( ) && !lastChunk ){
        // A single aggregate is larger than the whole buffer.
        if( fBuffer.size( ) * 2 > kMaxBufferWords ){
          ReportLine( "ERROR: found an aggregate larger than the maximum buffer size." );
          return false;
        }
        fBuffer.resize( fBuffer.size( ) * 2 );
        fBufferWords = fBuffer.size( );
        continue;                          // read the same position again
      }

      // Nothing usable left: the file ends with an unfinished aggregate.
      fStats.truncatedWords += wordsAvail;
      fBytesDone += fileLength - pos;
      break;
    }

    pos        += static_cast<uint64_t>( consumed ) * sizeof(uint32_t);
    fBytesDone += static_cast<uint64_t>( consumed ) * sizeof(uint32_t);

    if( lastChunk && consumed < wordsAvail ){
      // The file ends in the middle of an aggregate. Stop here, otherwise the
      // same tail would be read, and counted, once more.
      fStats.truncatedWords += wordsAvail - consumed;
      fBytesDone += fileLength - pos;
      pos = fileLength;
    }

    UpdateProgress( );
  }

  return true;
}

// ---------------------------------------------------------------------------
// Driving
// ---------------------------------------------------------------------------

bool RUReader::Read( const std::string& in, const std::string& out )
{
  return ReadMultiple( std::vector<std::string>( 1, in ), out );
}

bool RUReader::ReadMultiple( const std::vector<std::string>& inputFiles, const std::string& out )
{
  const size_t lastSlash = out.find_last_of( "/\\" );
  if( lastSlash != std::string::npos ){
    const std::string outDir = out.substr( 0, lastSlash );
    struct stat info;
    if( stat( outDir.c_str( ), &info ) != 0 ){
      std::cerr << "ERROR: Output directory '" << outDir << "' does not exist!" << std::endl;
      return false;
    }
  }

  fFileOutName = out;

  // The run context is small and read before anything else, so that it is
  // the first thing written to the output file.
  if( fUseRunContext ) fRunContext.Load( fRunContextDir );

  // Collect the files that actually carry data and the total size, so that the
  // progress bar covers the whole conversion and not a single file.
  std::vector<std::string> files;
  std::vector<uint64_t>    sizes;

  for( size_t i = 0; i < inputFiles.size( ); ++i ){
    uint64_t size = 0;
    if( !FileSize( inputFiles[i], size ) ){
      std::cerr << "ERROR: Input file '" << inputFiles[i] << "' does not exist!" << std::endl;
      return false;
    }
    if( size == 0 ){
      std::cerr << "WARNING: Input file '" << inputFiles[i] << "' is empty, skipping..."
                << std::endl;
      continue;
    }
    files.push_back( inputFiles[i] );
    sizes.push_back( size );
    fBytesTotal += size;
  }

  if( files.empty( ) ){
    std::cerr << "ERROR: none of the input files contains any data." << std::endl;
    return false;
  }

  std::cout << "Processing " << files.size( ) << " file(s), total size: "
            << ( fBytesTotal / 1024.0 / 1024.0 ) << " MB" << std::endl;

  fStats.startTime = std::chrono::steady_clock::now( );
  fProgressStart   = fStats.startTime;
  fProgressLast    = fStats.startTime;

  bool ok = true;

  for( size_t idx = 0; idx < files.size( ) && ok; ++idx ){

    std::ifstream input( files[idx].c_str( ), std::ios::binary );
    if( !input.is_open( ) ){
      std::cerr << "ERROR: Could not open input file '" << files[idx] << "' for reading!"
                << std::endl;
      ok = false;
      break;
    }

    if( fVerbose ){
      std::ostringstream msg;
      msg << "Processing file " << ( idx + 1 ) << "/" << files.size( ) << ": " << files[idx]
          << " (" << ( sizes[idx] / 1024.0 / 1024.0 ) << " MB)";
      ReportLine( msg.str( ) );
    }

    // Only the first file of a run carries the XDAQ header with the board
    // descriptions; the following ones continue with the board aggregates.
    uint64_t dataOffset = 0;
    const bool headerOk = ( idx == 0 )
      ? ReadHeader( input, files[idx], sizes[idx], dataOffset )
      : LocateData( input, files[idx], sizes[idx], dataOffset );

    if( !headerOk ){
      ok = false;
      break;
    }

    fBytesDone += dataOffset;

    ok = ReadData( input, dataOffset, sizes[idx] );

    input.close( );
  }

  FinishProgress( );

  fStats.endTime = std::chrono::steady_clock::now( );

  return ok;
}

void RUReader::Write( )
{
  if( !fTree ){
    std::cerr << "Nothing to write: the conversion never started." << std::endl;
    return;
  }

  std::cout << "Saving data to ROOT file..." << std::endl;

  fFileOut = fTree->GetCurrentFile( );
  fFileOut->cd( );

  std::cout << "Writing TTree with " << fTree->GetEntries( ) << " entries..." << std::endl;
  fTree->Write( 0, TObject::kOverwrite );

  // Written at the start already; again here in case anything changed since.
  WriteMetadata( fFileOut );

  std::cout << "Closing ROOT file..." << std::endl;
  fFileOut->Close( );
  // The file owned the tree, which is gone with it.
  delete fFileOut;
  fFileOut = nullptr;
  fTree    = nullptr;

  // Only now do the files get their final name.
  bool renamed = true;
  for( size_t k = 0; k < fPartNames.size( ); ++k ){
    const std::string final = ( k == 0 ) ? fFileOutName
                                         : RollOverName( fFileOutName, static_cast<int>( k ) );
    if( std::rename( fPartNames[k].c_str( ), final.c_str( ) ) != 0 ){
      std::cerr << "ERROR: cannot rename '" << fPartNames[k] << "' to '" << final << "': "
                << std::strerror( errno ) << std::endl;
      renamed = false;
    }
    else if( fPartNames.size( ) > 1 ){
      std::cout << "Wrote '" << final << "'." << std::endl;
    }
  }

  if( renamed ) std::cout << "Conversion completed successfully!" << std::endl;
  PrintStatistics( );
}

// ---------------------------------------------------------------------------
// Progress bar
// ---------------------------------------------------------------------------

void RUReader::ReportLine( const std::string& message )
{
  if( fProgressActive ) std::cout << "\r" << std::string( 110, ' ' ) << "\r";
  std::cout << message << std::endl;
  fProgressActive = false;
}

void RUReader::UpdateProgress( )
{
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now( );

  if( fProgressActive &&
      std::chrono::duration_cast<std::chrono::milliseconds>( now - fProgressLast ).count( ) < 100 )
    return;

  fProgressLast = now;

  const double total = fBytesTotal > 0 ? static_cast<double>( fBytesTotal ) : 1.0;
  double fraction = static_cast<double>( fBytesDone ) / total;
  if( fraction > 1.0 ) fraction = 1.0;

  const int barWidth = 40;
  const int filled   = static_cast<int>( barWidth * fraction );

  const double elapsed = std::chrono::duration_cast<std::chrono::duration<double>>(
                           now - fProgressStart ).count( );
  const double speed = elapsed > 0 ? ( fBytesDone / 1e6 ) / elapsed : 0.0;

  // A local stream keeps the formatting flags of std::cout untouched.
  std::ostringstream bar;
  bar << "[";
  for( int k = 0; k < barWidth; ++k ){
    if     ( k <  filled ) bar << "=";
    else if( k == filled ) bar << ">";
    else                   bar << " ";
  }
  bar << "] " << std::fixed << std::setprecision( 1 ) << ( fraction * 100 ) << "%  "
      << "[ " << ( fBytesDone / 1e6 ) << " / " << ( fBytesTotal / 1e6 ) << " MB ]  "
      << speed << " MB/s   ";

  std::cout << "\r" << bar.str( ) << std::flush;
  fProgressActive = true;
}

void RUReader::FinishProgress( )
{
  if( fProgressActive ){
    fBytesDone = fBytesTotal;
    fProgressLast = std::chrono::steady_clock::time_point( );
    fProgressActive = false;
    UpdateProgress( );
    fProgressActive = false;
    std::cout << std::endl;
  }
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

void RUReader::PrintStatistics( ) const
{
  if( fCoincidence ){ PrintCoincidenceStatistics( ); return; }

  std::cout << "\n" << std::string( 60, '=' ) << std::endl;
  std::cout << "                   CONVERSION STATISTICS" << std::endl;
  std::cout << std::string( 60, '=' ) << std::endl;

  const double seconds =
    std::chrono::duration_cast<std::chrono::duration<double>>( fStats.endTime - fStats.startTime ).count( );

  std::ostringstream out;
  out << std::fixed << std::setprecision( 2 );
  out << "Processing time:      " << seconds << " seconds\n";
  out << "Time stamp unit:      " << TimeUnitName( fTimeUnit ) << "\n";

  out << "\nData Processing:\n";
  out << "  Total aggregates:   " << fStats.totalAggregates << "\n";
  out << "  Total events:       " << fStats.totalEvents << "\n";
  out << "  Corrupted buffers:  " << fStats.corruptedBuffers << "\n";
  out << "  Failed boards:      " << fStats.failedBoards << "\n";
  out << "  Resynchronisations: " << fStats.resyncWords << " word(s) skipped\n";
  out << "  Truncated tail:     " << fStats.truncatedWords << " word(s)\n";
  out << "  Unknown board ids:  " << fStats.unknownBoards << "\n";
  out << "  Dropped events:     " << fStats.droppedEvents << "\n";
  if( fStats.fakeEvents )
    out << "  Roll-over events:   " << fStats.fakeEvents << " (fake events from the boards)\n";

  if( fStats.totalAggregates > 0 )
    out << "  Avg events/agg.:    " << std::setprecision( 1 )
        << static_cast<double>( fStats.totalEvents ) / fStats.totalAggregates << "\n";

  if( seconds > 0 )
    out << "  Processing rate:    " << std::setprecision( 0 )
        << fStats.totalEvents / seconds << " events/sec\n";

  out << std::setprecision( 3 );
  out << "\nEvents per Channel:\n";

  for( int board = 0; board < kMaxBoards; ++board ){

    bool any = false;
    for( int ch = 0; ch < kMaxChannels; ++ch )
      if( fChannels[board][ch].events > 0 ){ any = true; break; }
    if( !any ) continue;

    out << "  Board " << board << " (" << fBoards[board].name << "):\n";

    for( int ch = 0; ch < kMaxChannels; ++ch ){

      const ChannelState& state = fChannels[board][ch];
      if( state.events == 0 ) continue;

      // Convert the last time stamp to a wall clock duration.
      const uint64_t unitPs = ( fTimeUnit == TimeUnit::Raw ) ? fBoards[board].psPerTick
                                                             : TimeUnitPicoseconds( fTimeUnit );
      const double totalSeconds = static_cast<double>( state.maxStamp ) * unitPs * 1e-12;
      const int hours   = static_cast<int>( totalSeconds / 3600 );
      const int minutes = static_cast<int>( ( totalSeconds - hours * 3600 ) / 60 );
      const double rest = totalSeconds - hours * 3600 - minutes * 60;

      out << "    Ch " << std::setw( 2 ) << ch << ": " << std::setw( 10 ) << state.events
          << " events (highest TS: " << state.maxStamp
          << " = " << hours << "h " << minutes << "m " << rest << "s)";

      if( state.epoch > 0 ){
        out << "\n           counter wraps: " << state.epoch;
        // Which of the two mechanisms produced them matters when a run looks
        // wrong: a marker count is the board's own, an inferred one is a guess.
        if( state.trustMarkers )
          out << " (" << state.rollOverMarkers << " reported by the board)";
        else if( state.softwareWraps > 0 )
          out << " (inferred; this board reports no roll-over)";
      }
      out << "\n";
    }
  }

  const double corruptedRate = fStats.totalAggregates > 0
    ? ( 100.0 * fStats.corruptedBuffers / fStats.totalAggregates ) : 0.0;

  out << std::setprecision( 2 );
  out << "\nData Quality:\n";
  out << "  Corruption rate:    " << corruptedRate << "%\n";
  out << "  Counter wraps:      " << fStats.timeStampWraps << "\n";
  if( fStats.saturatedEvents )
    out << "  Saturated events:   " << fStats.saturatedEvents << " (energy unusable)\n";
  if( fStats.deadTimeEvents )
    out << "  Dead time before:   " << fStats.deadTimeEvents << " event(s)\n";
  if( fStats.lostTriggerTags )
    out << "  Lost-trigger tags:  " << fStats.lostTriggerTags
        << " (one per N lost triggers, N from 0x1nA0[17:16], default 1024)\n";

  if( fStats.noTimeStampEvents )
    out << "  WARNING: " << fStats.noTimeStampEvents << " event(s) without a time stamp word,"
        << " written with Timestamp = 0\n"
        << "           (on 16 channel boards, as the even channel of the couple).\n"
        << "           The board does not record time stamps/energies: Board Configuration\n"
        << "           0x8000 bits 18/19 are off.\n";
  if( fStats.noEnergyEvents )
    out << "  WARNING: " << fStats.noEnergyEvents << " event(s) without an energy (PHA) or"
        << " charge (PSD) word,\n"
        << "           written with Energy = 0 (EnergyShort = EnergyLong = 0) and PU = 0.\n"
        << "           The board does not record time stamps/energies: Board Configuration\n"
        << "           0x8000 bits 18/19 are off.\n";
  if( fStats.failedBoards > 0 )
    out << "  WARNING: " << fStats.failedBoards << " board failure(s) detected!\n";
  if( corruptedRate > 1.0 )
    out << "  WARNING: High corruption rate detected!\n";

  std::cout << out.str( );
  std::cout << std::string( 60, '=' ) << std::endl;
}
