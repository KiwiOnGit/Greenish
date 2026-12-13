// IPSW -> ready-to-boot package for the Purplish app (and ipsw2root --package).
// Does in code what ~/Developer/ios-device-rootfs/tools/mkpackage.sh + native/tools/mkoverlay.sh do with
// ditto/plutil/python, minus the priming boot and the prune (see README "Package").
#include "ipsw.h"
#import <Foundation/Foundation.h>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace ipsw {

namespace fs = std::filesystem;

// One entry per supported build. Keys are the public per-build keys (theapplewiki
// "Keys:BrightonMaps_10B329_(iPhone3,1)"); URL is Apple's CDN (honours Range).
static const Firmware kFirmware[] = {
    {"ios6.1.3", "iPhone3,1", "6.1.3", "10B329", "n90ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-2610.20130319.Bedr4/iPhone3,1_6.1.3_10B329_Restore.ipsw",
     "iPhone3,1_6.1.3_10B329_Restore.ipsw", 938891219ull,
     "c676166434b79cbde341e094000dfc47b3161034371b25a9054880a757d73aead553a317",
     "19dc906dbea48840bb32c20add34ac2ac3c2e599370b9b0964a13212dd8aa7e4",
     "4a44e07427942e3f0769cd2fb748f60e"},
    // iPhone 5 (GSM), "Keys:BrightonMaps_10B329_(iPhone5,1)"; size and SHA-1 checked against Apple's file.
    {"ios6.1.3", "iPhone5,1", "6.1.3", "10B329", "n41ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-2341.20130319.C24tg/iPhone5,1_6.1.3_10B329_Restore.ipsw",
     "iPhone5,1_6.1.3_10B329_Restore.ipsw", 1037540044ull,
     "de2a02689a24f1e2a52b7a796a657bfc9569d308d84fc27c1b4c621ae8fad32eeaa092cb",
     "2654f2831d53b29305f058aa6b10c56d89746f40c9aeb49e5b98d8babd405011",
     "808ad8f82e5c0fa986dc52fd1c0e1b01"},
    // iPhone 4S, "Keys:BrightonMaps_10B329_(iPhone4,1)" from api.ipsw.me/v4/keys/ipsw/iPhone4,1/10B329 (RootFS
    // 048-2613-005.dmg); URL, size, SHA-1 (7a62ee60b574301a6aafc48dcc9cccf0894ffb27) from api.ipsw.me/v4/ipsw/iPhone4,1/10B329.
    {"ios6.1.3", "iPhone4,1", "6.1.3", "10B329", "n94ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-2611.20130319.Fr54r/iPhone4,1_6.1.3_10B329_Restore.ipsw",
     "iPhone4,1_6.1.3_10B329_Restore.ipsw", 965016471ull,
     "d4685a3c01a0b6f762350191d98b8964d4c7af349aa84bacef828be9683514ccf44a8426",
     "bd500bdc2a66aba636311037b9bd2b6ab3bd7374542352225d5be0c23998dd84",
     "fabb698a3b2e845d7ad6849fbc067870"},
    // iPad mini (Wi-Fi), bring-up. "Keys:BrightonMaps_10B329_(iPad2,5)" from api.ipsw.me/v4/keys/ipsw/iPad2,5/10B329 (RootFS
    // 048-2615-005.dmg); URL, size, SHA-1 (02a679b092037c2086fb27646c1ca2698307c7f4) from api.ipsw.me/v4/ipsw/iPad2,5/10B329.
    {"ios6.1.3", "iPad2,5", "6.1.3", "10B329", "p105ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-2417.20130319.Nh23w/iPad2,5_6.1.3_10B329_Restore.ipsw",
     "iPad2,5_6.1.3_10B329_Restore.ipsw", 859761674ull,
     "b5fae2d8574262151e3f26ef61fa7527df9e8958455b90b4ef76d2a7e21a53944576926a",
     "5203eb92667cfe7fe1aa312f39d1d6607817043ec45377c9f722232c4189a078",
     "551f456d1ac01141dd5592f6c3d98119"},
    // iPhone 3GS, bring-up. "Keys:BrightonMaps_10B329_(iPhone2,1)" from api.ipsw.me/v4/keys/ipsw/iPhone2,1/10B329 (RootFS
    // 048-2484-005.dmg); URL, size, SHA-1 (15e92a89ff3caf51523962fdb125e918d78c1807) from api.ipsw.me/v4/ipsw/iPhone2,1/10B329.
    {"ios6.1.3", "iPhone2,1", "6.1.3", "10B329", "n88ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-2371.20130319.715gt/iPhone2,1_6.1.3_10B329_Restore.ipsw",
     "iPhone2,1_6.1.3_10B329_Restore.ipsw", 822996462ull,
     "4bcdd29f167775f32fd7c6bfec2e1f2ffec9b8d7bf72832092a8be71501e347c459e9bc5",
     "996a2c74eb22cc2d8ee043143a6cf3bfc2562b9e9c2501ba2edfbf205442e054",
     "4f1b8e51a7c8d8c4eec033057b12c02e"},
    // iOS 6.1.4 on the iPhone 5 (GSM); 6.1.4 shipped for the iPhone 5 only. Keys "BrightonMaps_10B350_(iPhone5,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone5,1/10B350 (RootFS 048-2939-001.dmg; DeviceTree key/IV same as 10B329); URL, size,
    // SHA-1 (53b6aa61ee9c258ea66d8c28bb5bfe3fd4ba7939) from api.ipsw.me/v4/ipsw/iPhone5,1/10B350.
    {"ios6.1.4", "iPhone5,1", "6.1.4", "10B350", "n41ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-3403.20130502.Xerz1/iPhone5,1_6.1.4_10B350_Restore.ipsw",
     "iPhone5,1_6.1.4_10B350_Restore.ipsw", 1037550400ull,
     "1ab23a9c9e6c04f64cb817f3340e34bfba08f1d600c95cf568c8af0d97e9f8d25dabd066",
     "2654f2831d53b29305f058aa6b10c56d89746f40c9aeb49e5b98d8babd405011",
     "808ad8f82e5c0fa986dc52fd1c0e1b01"},
    // iOS 6.1.6 on the iPhone 3GS; 6.1.6 shipped for the 3GS only. Keys "BrightonMaps_10B500_(iPhone2,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone2,1/10B500 (RootFS 048-2955-001.dmg); URL, size, SHA-1
    // (eb7f495760a500bb284b07f11492a4fadf687802) from api.ipsw.me/v4/ipsw/iPhone2,1/10B500.
    {"ios6.1.6", "iPhone2,1", "6.1.6", "10B500", "n88ap",
     "https://secure-appldnld.apple.com/iOS6.1/091-3457.20140221.Btt3e/iPhone2,1_6.1.6_10B500_Restore.ipsw",
     "iPhone2,1_6.1.6_10B500_Restore.ipsw", 822970962ull,
     "7ab6f9149d78ade9b6900740a8312d6f81bf75be6688e72d9048fdf1ec0f231e1e6c3705",
     "2da1c0226ba06b05404523810a5c65b0960b0c2a7f08f34f2ec6b41f4ec755ea",
     "a16a5ccd5caf61d6d6531fcd1cca939c"},
    // iOS 7.1.2 on the iPhone 4, bring-up, incomplete (branch ios-versions). "Keys:Sochi_11D257_(iPhone3,1)"; URL, size, SHA-1
    // (81da17b3e893a61508fe203849b7e1f60e2127b1) from api.ipsw.me.
    {"ios7.1.2", "iPhone3,1", "7.1.2", "11D257", "n90ap",
     "https://secure-appldnld.apple.com/iOS7.1/031-4812.20140627.cq6y8/iPhone3,1_7.1.2_11D257_Restore.ipsw",
     "iPhone3,1_7.1.2_11D257_Restore.ipsw", 1204958925ull,
     "38d0320d099b9dd34ffb3308c53d397f14955b347d6a433fe173acc2ced1ae78756b3684",
     "b93c3a564dc36e184871e246fa8df725ecebafb38c042b6302b333c39e7d1787",
     "d2f224a2d7e04461ec12ac81f91d657a"},
    // iOS 7.1.2 on the iPhone 5 (GSM), bring-up. Keys "Sochi_11D257_(iPhone5,1)" from api.ipsw.me/v4/keys/ipsw/iPhone5,1/11D257;
    // URL, size, SHA-1 (bf9be36c5141da03213507d2ca1813421fed83e3) from api.ipsw.me/v4/ipsw/iPhone5,1/11D257.
    {"ios7.1.2", "iPhone5,1", "7.1.2", "11D257", "n41ap",
     "https://secure-appldnld.apple.com/iOS7.1/031-4773.20140627.undN4/iPhone5,1_7.1.2_11D257_Restore.ipsw",
     "iPhone5,1_7.1.2_11D257_Restore.ipsw", 1363433485ull,
     "8c30eed8dd8eadf2176503e7572dfb2e224cde1a23a592fc2494809c31a06c8b2e072738",
     "8beb5689ce60d11ead1a186555b356396cb78074dc202c22a99dc778d5985bfe",
     "30b5c905dd1418a0ee860b81fb311672"},
    // iOS 7.1.2 on the iPhone 5s (GSM), A7 arm64 bring-up. Keys "Sochi_11D257_(iPhone6,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone6,1/11D257 (DeviceTree is IMG4 .im4p); URL, size, SHA-1
    // (d4b2280d210ec61c14a8c82ddde50d8da3b40e31) from api.ipsw.me/v4/ipsw/iPhone6,1/11D257.
    {"ios7.1.2", "iPhone6,1", "7.1.2", "11D257", "n51ap",
     "https://secure-appldnld.apple.com/iOS7.1/031-4821.20140627.ZhtJx/iPhone6,1_7.1.2_11D257_Restore.ipsw",
     "iPhone6,1_7.1.2_11D257_Restore.ipsw", 1541699106ull,
     "ff95d392a307dfd6bb4f6d9ad4ef5db2ab50e015cee5366b5195090a1b4f4c84a86f30f5",
     "83f82bb816d59b13451b1fbc21332b730f5138e40148f8815767f1f92b0f16cb",
     "4955c27b46e5eaf7e7b3829da15fefcf"},
    // iOS 7.0.1 on the iPhone 5s (11A470a; the 5s shipped with 7.0, Apple's first 5s restore image is 7.0.1). Keys
    // "Innsbruck_11A470a_(iPhone6,1)" from api.ipsw.me/v4/keys/ipsw/iPhone6,1/11A470a; URL, size, SHA-1
    // (df7c1790291470e1a734f16adc122c3b1dc993f2) from api.ipsw.me/v4/device/iPhone6,1.
    {"ios7.0.1", "iPhone6,1", "7.0.1", "11A470a", "n51ap",
     "https://secure-appldnld.apple.com/iOS7/031-0290.20130914.khyTp/iPhone6,1_7.0.1_11A470a_Restore.ipsw",
     "iPhone6,1_7.0.1_11A470a_Restore.ipsw", 1489997303ull,
     "7d68225f85c5be2ac566860d0e181fbce3f373366d50fcf77a4b9ef7693fac676d3703e5",
     "c59a43d6ad9eb4389b11094d88b1255ee09e84bf99f5f0a40f59724eecbe3752",
     "e751f67e587827078385f9062d916915"},
    // iOS 8.0 on the iPhone 5s (12A365, xnu-2783), bring-up. Keys from api.ipsw.me/v4/keys/ipsw/iPhone6,1/12A365;
    // URL, size, SHA-1 (a1fdf212c4cd705bc5c81c5e79b98f951206a298) from api.ipsw.me/v4/device/iPhone6,1.
    {"ios8.0", "iPhone6,1", "8.0", "12A365", "n51ap",
     "https://secure-appldnld.apple.com/iOS8/031-05671.20140917.dyJlj/iPhone6,1_8.0_12A365_Restore.ipsw",
     "iPhone6,1_8.0_12A365_Restore.ipsw", 2052054872ull,
     "f258775d5eddff4adf0e6999bc202f2fb291d7a65770d600befbe46d7640bbc318d8e238",
     "980d2fe4899695ca16028736ad816f2517259c1dcec6f7215e4de68932777f50",
     "b2820454786950e9ff0e348f88a1b113"},
    // iOS 5.0 on the iPhone 4, bring-up (branch ios-versions; untested: only the 4S IPSW was booted). Keys
    // "Telluride_9A334_(iPhone3,1)" from api.ipsw.me/v4/keys/ipsw/iPhone3,1/9A334 (RootFS 018-7879-364.dmg); URL, size,
    // SHA-1 (8f070dc74f5dae469d655d8795fbc7cd13466f01) from api.ipsw.me/v4/ipsw/iPhone3,1/9A334.
    {"ios5.0", "iPhone3,1", "5.0", "9A334", "n90ap",
     "https://secure-appldnld.apple.com/iPhone4/041-8358.20111012.FFc34/iPhone3,1_5.0_9A334_Restore.ipsw",
     "iPhone3,1_5.0_9A334_Restore.ipsw", 811948143ull,
     "5e5c52fd7e439936d89659b5aa4f79206cd64f09c9961e9d4712a0131075966e2271b354",
     "0c1e3e471b1cf6633c992f556f93257e6e2c295af77da52522c93b19a3b03f2a",
     "405679c2f3366b32cce54faf77651611"},
    // iOS 5.0 on the iPhone 4S, bring-up (branch ios-versions). Keys "Telluride_9A334_(iPhone4,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone4,1/9A334 (RootFS 038-2711-006.dmg); URL, size, SHA-1
    // (254b52c3404c17b88a3c1f12a6b67426769e0aa6) from api.ipsw.me/v4/ipsw/iPhone4,1/9A334.
    {"ios5.0", "iPhone4,1", "5.0", "9A334", "n94ap",
     "https://secure-appldnld.apple.com/iPhone4/041-1317.20111012.UVTgr/iPhone4,1_5.0_9A334_Restore.ipsw",
     "iPhone4,1_5.0_9A334_Restore.ipsw", 835490060ull,
     "d40e28ae28f41418e6e1586c4bb575731995e8f873d0b37efa9601f252982ef82961200d",
     "7b809ade8dbbd5865598f7047af87ea90469a77f137006c3954a549fb4bab083",
     "79369b6cade94fda78614f83522c5735"},
    // iOS 5.1.1 on the iPhone 4S, bring-up. Keys "Hoodoo_9B206_(iPhone4,1)" from api.ipsw.me/v4/keys/ipsw/iPhone4,1/9B206
    // (RootFS 038-4356-009.dmg); URL, size, SHA-1 (ac99928cc52fcb24502959ace3c36a63ba75ab6c) from api.ipsw.me/v4/ipsw/iPhone4,1/9B206.
    {"ios5.1.1", "iPhone4,1", "5.1.1", "9B206", "n94ap",
     "https://secure-appldnld.apple.com/iOS5.1.1/041-4346.20120427.1RuDG/iPhone4,1_5.1.1_9B206_Restore.ipsw",
     "iPhone4,1_5.1.1_9B206_Restore.ipsw", 841767623ull,
     "812b2ca06fb59273fb15cf7acfaec59b300e103fa8df1987ef99d7b74124e660d7d40fb2",
     "ad3386987c2600af647827279fa2a484b30d3c51d6be7a61674aed5816842c93",
     "05015cdfa2d2443ce345b59eab9fb23b"},
    // iOS 5.1.1 on the iPhone 4, bring-up. Keys "Hoodoo_9B206_(iPhone3,1)" from api.ipsw.me/v4/keys/ipsw/iPhone3,1/9B206
    // (RootFS 038-4292-008.dmg); URL, size, MD5 (a4f25b2af99580f1e69c8277d0208237) from api.ipsw.me/v4/ipsw/iPhone3,1/9B206
    // (its SHA-1 field is wrong; the file's SHA-1 is a03a29c4dd2016edb3da72c3e26e30fbf0f42b2f).
    {"ios5.1.1", "iPhone3,1", "5.1.1", "9B206", "n90ap",
     "https://secure-appldnld.apple.com/iOS5.1.1/041-4293.20120427.3DRyb/iPhone3,1_5.1.1_9B206_Restore.ipsw",
     "iPhone3,1_5.1.1_9B206_Restore.ipsw", 821442817ull,
     "e897c2d0aaaea8f2752ff6e144c6efc3158a5dad13c6b95ebe8b99885fc6ad0f6b5448f7",
     "2f2cf5c8ee5515b0889d0f1c9a071e353c210f616db22a3389b4bc6c45d1ab00",
     "863b51688385f28267112e02bb7cf910"},
    // iOS 5.1.1 on the iPhone 3GS, bring-up. Keys "Hoodoo_9B206_(iPhone2,1)" from api.ipsw.me/v4/keys/ipsw/iPhone2,1/9B206
    // (RootFS 038-4355-009.dmg); URL, size, SHA-1 (2a35ac00cd00c4bc499a971391b99471bf2fdd05) from api.ipsw.me/v4/ipsw/iPhone2,1/9B206.
    {"ios5.1.1", "iPhone2,1", "5.1.1", "9B206", "n88ap",
     "https://secure-appldnld.apple.com/iOS5.1.1/041-4347.20120427.o2yov/iPhone2,1_5.1.1_9B206_Restore.ipsw",
     "iPhone2,1_5.1.1_9B206_Restore.ipsw", 720391327ull,
     "c936f013db5f0e70d8f662fd717bc2e3a208e043afa004fc61e2719720d04906679fbd58",
     "071152f5f0c474793411d5930535032767d070693f4d2a20fa844c1598f3c466",
     "43ccae6d2e8b96ed20a956d784cf5421"},
    // iOS 4.2.1 on the iPhone 4, bring-up (branch ios-versions). Keys "Jasper_8C148_(iPhone3,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone3,1/8C148; URL, size, SHA-1 (b8b485c111fc25515487dbada0f2e630b66ccdb1)
    // from api.ipsw.me/v4/ipsw/iPhone3,1/8C148.
    {"ios4.2.1", "iPhone3,1", "4.2.1", "8C148", "n90ap",
     "https://secure-appldnld.apple.com/iPhone4/061-9858.20101122.Er456/iPhone3,1_4.2.1_8C148_Restore.ipsw",
     "iPhone3,1_4.2.1_8C148_Restore.ipsw", 654550096ull,
     "b2ee5018ef7d02e45ef67449d9e2ed5f876efae949de64a9a93dbcf7ff9ed84e041e9167",
     "91fb8c543820ad313578a175d28e74caac973759a766167e423d872dae361ca7",
     "ea8153bd8ef0b7965e1855959f8706ed"},
    // iOS 4.0 on the iPhone 4, bring-up. Keys (RootFS 018-6303-385.dmg, DeviceTree) from api.ipsw.me/v4/keys/ipsw/iPhone3,1/8A293;
    // URL and size from api.ipsw.me/v4/ipsw/iPhone3,1/8A293. Its SHA-1 there is wrong: the download (MD5
    // 8717be79fb38cd83aa5e5956eb0608b7, as listed) has SHA-1 171c2a3995fa149f2a369ccd87f82c5c30da3f88.
    {"ios4.0", "iPhone3,1", "4.0", "8A293", "n90ap",
     "https://secure-appldnld.apple.com/iPhone4/061-7380.20100621,Vfgb5/iPhone3,1_4.0_8A293_Restore.ipsw",
     "iPhone3,1_4.0_8A293_Restore.ipsw", 607363121ull,
     "8b2915719d9f90ba5521faad1eadbb3d942991bd55e5a0709f26e9db3931517e054afa50",
     "713f68ac63cc25ab91d8d1eab951b2d32dd3e7a4be3a9cab13f2d71c7017225e",
     "3fbb3880298f43dfb7d1bd258b58163d"},
    // iOS 4.3.5 on the iPhone 4, bring-up (branch ios-versions). Keys "Durango_8L1_(iPhone3,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone3,1/8L1 (RootFS 038-2288-002.dmg); URL, size, SHA-1
    // (7099307319c669356955e9aff11a3129d6b8d8b4, checked on the download) from api.ipsw.me/v4/ipsw/iPhone3,1/8L1.
    {"ios4.3.5", "iPhone3,1", "4.3.5", "8L1", "n90ap",
     "https://secure-appldnld.apple.com/iPhone4/041-1966.20110721.V3Ufe/iPhone3,1_4.3.5_8L1_Restore.ipsw",
     "iPhone3,1_4.3.5_8L1_Restore.ipsw", 698976299ull,
     "e5e061077217c4937e14d9c4ae1eeb8d69827aa4838168033dd5f1806ab485306a8aa3cf",
     "6e5c635103889247829075ded26d2f60a1d44caba3f23a9c55e97dfdc52883ae",
     "1d4ef80ab147f5bce75d73c49f82e932"},
    // iOS 4.3.5 on the iPhone 3GS, bring-up. Keys "Durango_8L1_(iPhone2,1)" from api.ipsw.me/v4/keys/ipsw/iPhone2,1/8L1
    // (RootFS 038-2287-002.dmg); URL, size, SHA-1 (80119c009590066dc093ccaeafc9056c05fb73ff, checked on the download)
    // from api.ipsw.me/v4/ipsw/iPhone2,1/8L1.
    {"ios4.3.5", "iPhone2,1", "4.3.5", "8L1", "n88ap",
     "https://secure-appldnld.apple.com/iPhone4/041-1965.20110721.gxUB5/iPhone2,1_4.3.5_8L1_Restore.ipsw",
     "iPhone2,1_4.3.5_8L1_Restore.ipsw", 440577895ull,
     "8b04eb7e4c4c3bea36693fee2369d48c667083ae79ddea8c02f5ce9da30a74cb20707328",
     "deb9a15d51db86b7da30f4049185538550f6ed7f81b6bb5131d212e925d99385",
     "4312d896a5dc92b382e7ec0e377eafb3"},
    // iOS 3.1.3 on the iPhone 3GS, bring-up (branch ios-versions). Keys "SUNorthstarTwo_7E18_(iPhone2,1)" from
    // api.ipsw.me/v4/keys/ipsw/iPhone2,1/7E18; URL, size, SHA-1 (8cb3775e62c6f72059a962bf891b4e145b965052)
    // from api.ipsw.me/v4/ipsw/iPhone2,1/7E18.
    {"ios3.1.3", "iPhone2,1", "3.1.3", "7E18", "n88ap",
     "https://secure-appldnld.apple.com/iPhone/061-7472.20100202.8tugj/iPhone2,1_3.1.3_7E18_Restore.ipsw",
     "iPhone2,1_3.1.3_7E18_Restore.ipsw", 305122343ull,
     "9b3fd35bad7d5307d85ce4b38b8e56bd680ef5a72a8f3b615f8d4f16c14bdcf3c3b24c6c",
     "2427e2c9330e9fdbc1b48111fe5c0c1e48f3460774079ebe5db8d504463e38db",
     "10ec8038e1464807987c360d3cf84de8"},
    // iPhone OS 3.0 (build 7A341, "Kirkwood") on the iPhone 3GS, 3G and 2G, bring-up. URL, size, SHA-1 from
    // api.ipsw.me/v4/ipsw/<device>/7A341; keys from api.ipsw.me/v4/keys/ipsw/<device>/7A341, except the 3GS rootfs key
    // (018-5302-002.dmg), which api.ipsw.me lacks: from theiphonewiki.com Kirkwood_7A341_(iPhone2,1) (archive.org copy).
    {"ios3.0", "iPhone2,1", "3.0", "7A341", "n88ap",   // SHA-1 d8534408c8679c830fd0c4e36ef9762c11ef73df
     "https://secure-appldnld.apple.com/iPhone/061-6582.20090617.LlI87/iPhone2,1_3.0_7A341_Restore.ipsw",
     "iPhone2,1_3.0_7A341_Restore.ipsw", 312292933ull,
     "7d779fed28961506ca9443de210224f211790192b2a2308b8bc0e7d4a2ca61a68e26200e",
     "14370497f039b5caf3583cfa89cfd626147df4c37c63ab3a3fc110765d3d0585",
     "c6f3b155a71d2a61d14f78f6230bb20e"},
    {"ios3.0", "iPhone1,2", "3.0", "7A341", "n82ap",   // SHA-1 94f1fb43de12bff0f168ce690b7e794cc6220ae3
     "https://secure-appldnld.apple.com/iPhone/061-6578.20090617.VfgtU/iPhone1,2_3.0_7A341_Restore.ipsw",
     "iPhone1,2_3.0_7A341_Restore.ipsw", 241229233ull,
     "8d5d1fea02d627c9e9b0d994c3cfdeaab9780c86ac908db15461efe44eddd19f8924b6b2",
     "1852158326954e1379ee3aebe1d5c50c", "5e6bca89f06c8dc4f3868fa4caba9d40"},
    {"ios3.0", "iPhone1,1", "3.0", "7A341", "m68ap",   // SHA-1 2afd3f8ede17390737f508473ed205506a0bd23f
     "https://secure-appldnld.apple.com/iPhone/061-6580.20090617.XsP76/iPhone1,1_3.0_7A341_Restore.ipsw",
     "iPhone1,1_3.0_7A341_Restore.ipsw", 240394111ull,
     "25cce378de209d8fb6ec45ecbe7525695272b81fe38bbad76e979ac3921c3614ed162c87",
     "e564420353b18c7e4c380d6528a2ee6b", "6c190b94d74681d8bff4c069054b7057"},
    // iPhone OS 1.0 on the iPhone 2G, bring-up (branch ios-versions). Rootfs key (694-5262-39.dmg, encrcdsa v1) from
    // api.ipsw.me/v4/keys/ipsw/iPhone1,1/1A543a; the DeviceTree is an 8900-wrapped img2 (fixed 0x837 key, no per-build key).
    // URL, size, SHA-1 (fb8bb3ee2e9a997affbb97868599f2995c78209c) from api.ipsw.me/v4/ipsw/iPhone1,1/1A543a.
    {"ios1.0", "iPhone1,1", "1.0", "1A543a", "m68ap",
     "https://secure-appldnld.apple.com/iPhone/061-3538.20070629.B7vXa/iPhone1,1_1.0_1A543a_Restore.ipsw",
     "iPhone1,1_1.0_1A543a_Restore.ipsw", 95604348ull,
     "28c909fc6d322fa18940f03279d70880e59a4507998347c70d5b8ca7ef090ecccc15e82d", "", ""},
    // iPhone OS 2.0 on the iPhone 3G, bring-up (branch ios-versions). Keys from api.ipsw.me/v4/keys/ipsw/iPhone1,2/5A347
    // (RootFS 018-3782-2.dmg; DeviceTree.n82ap.img3 AES-128); URL, size, SHA-1 (af9506ca0034e462674f9f59c5406f159eaf9fc1)
    // from api.ipsw.me/v4/ipsw/iPhone1,2/5A347.
    {"ios2.0", "iPhone1,2", "2.0", "5A347", "n82ap",
     "https://secure-appldnld.apple.com/iPhone/061-4955.20080710.bgt53/iPhone1,2_2.0_5A347_Restore.ipsw",
     "iPhone1,2_2.0_5A347_Restore.ipsw", 235957125ull,
     "2cfca55aabb22fde7746e6a034f738b7795458be9902726002a8341995558990f41e3755",
     "b166c4676bf65ffcaab58b5f0b78fe7d", "f801d9f5a539a4cff9a2346593cc0e94"},
    // iPhone OS 2.2.1 on the iPhone 3G, bring-up (branch ios-versions). Keys from api.ipsw.me/v4/keys/ipsw/iPhone1,2/5H11
    // (RootFS 018-4451-16.dmg; DeviceTree.n82ap.img3 AES-128); URL, size, SHA-1 (e0098e6fab5c90b59e067e03ae3ccd4a7cd0f39c)
    // from api.ipsw.me/v4/ipsw/iPhone1,2/5H11.
    {"ios2.2.1", "iPhone1,2", "2.2.1", "5H11", "n82ap",
     "https://secure-appldnld.apple.com/iPhone/061-5828.20090127.aQLi8/iPhone1,2_2.2.1_5H11_Restore.ipsw",
     "iPhone1,2_2.2.1_5H11_Restore.ipsw", 258359073ull,
     "ee4eeeb62240c1378c739696dff9fef2c88834e98877f55a29c147e7d5b137967197392a",
     "f60dc6fbebd1c95dbbed418a427a8175", "8271a7a08c5f50369bbad5345dcf9311"},
};

// "<os>" = the OS's first row (iPhone 4); "<os>:<board>" = that board's row.
const Firmware* known_firmware(const std::string& profile) {
    size_t c = profile.find(':');
    std::string os = profile.substr(0, c), board = c == std::string::npos ? "" : profile.substr(c + 1);
    for (auto& f : kFirmware)
        if (os == f.profile && (board.empty() || strcasecmp(board.c_str(), f.board) == 0)) return &f;
    return nullptr;
}

// "6" for most rows; the full version ("2.2.1") when an earlier row has the same major but another version, so two
// firmwares of one major (ios2.0, ios2.2.1) keep separate packages.
std::string package_os_tag(const Firmware* fw) {
    if (!fw) return "6";
    std::string major(fw->version, strcspn(fw->version, "."));
    for (auto& f : kFirmware) {
        if (&f == fw) break;
        if (strcmp(f.version, fw->version) != 0 && std::string(f.version, strcspn(f.version, ".")) == major)
            return fw->version;
    }
    return major;
}

static const char* kStamp = ".purplish-package";
// Bump when the package layout or content rules change: older packages are rebuilt (2 = pruned like prune.py).
static const char* kVersionLine = "version\t4\n";   // 3: overlay-base has the GL override switch; 4: no language trim
// Oldest stamp still accepted as is. 3 -> 4 only stopped the language trim: a v3 package keeps working (English only),
// so it is not rebuilt; rebuilding would send the user through the IPSW restore again.
static const char* kAcceptLines[] = {"version\t3\n", "version\t4\n"};

bool package_ready(const std::string& pkgdir) {
    struct stat st;
    FILE* f = fopen((pkgdir + "/" + kStamp).c_str(), "r");
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    bool ok = false;
    for (const char* v : kAcceptLines) ok = ok || strstr(buf, v);
    return ok && stat((pkgdir + "/rootfs/sbin/launchd").c_str(), &st) == 0 &&
           stat((pkgdir + "/overlay-base").c_str(), &st) == 0 && stat((pkgdir + "/DeviceTree.bin").c_str(), &st) == 0;
}

static void remove_tree(const std::string& p) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(p, ec))) return;
    // hfs_extract leaves every dir owner-writable (mode | 0700), but be safe with trees from elsewhere.
    for (auto it = fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_directory(ec) && !it->is_symlink(ec)) ::chmod(it->path().c_str(), 0755);
    ::chmod(p.c_str(), 0755);
    fs::remove_all(p, ec);
}

static bool mkdirs(const std::string& p, std::string* err) {
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec) { *err = "mkdir " + p + ": " + ec.message(); return false; }
    return true;
}

static bool write_file(const std::string& p, const void* data, size_t n, std::string* err) {
    FILE* f = fopen(p.c_str(), "wb");
    if (!f || fwrite(data, 1, n, f) != n) { if (f) fclose(f); *err = "cannot write " + p; return false; }
    fclose(f);
    return true;
}

// Data a boot never reads, which otherwise costs first-boot and lookup work (mobileassetd unpacks PreinstalledAssets).
// Nothing language related is trimmed (.lproj, keyboards, dictionaries, voices, CJK input data): Preferences.framework's
// localizations are Setup.app's language list (PSLanguageSelector maps each AppleLanguages entry to one), so the old
// English-only trim left Setup offering English alone.
static uint64_t prune_rootfs(const std::string& T) {
    std::error_code ec;
    uint64_t removed = 0;
    auto rm = [&](const std::string& rel) {
        fs::path p = fs::path(T) / rel;
        if (!fs::exists(fs::symlink_status(p, ec))) return;
        for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_symlink(ec)) continue;
            if (it->is_regular_file(ec)) removed += it->file_size(ec);
            else if (it->is_directory(ec)) ::chmod(it->path().c_str(), 0755);
        }
        ec.clear();
        if (fs::is_regular_file(fs::symlink_status(p, ec))) removed += fs::file_size(p, ec);
        ::chmod(p.c_str(), 0755);
        fs::remove_all(p, ec);
    };
    auto keep_only = [&](const std::string& rel, const std::function<bool(const std::string&)>& keep) {
        fs::path base = fs::path(T) / rel;
        if (!fs::is_directory(base, ec)) return;
        std::vector<std::string> names;
        for (auto& e : fs::directory_iterator(base, ec)) names.push_back(e.path().filename().string());
        for (auto& n : names) if (!keep(n)) rm(rel + "/" + n);
    };
    for (auto x : {".Trashes", ".file", ".fseventsd"}) rm(x);
    rm("usr/standalone/update");
    keep_only("private/var/mobile/Library/PreinstalledAssets", [](const std::string&) { return false; });
    return removed;
}

// overlay-base: what a fresh restore + ios-user need, nothing more, so the first boot runs Setup.app like a new iPhone:
// the GL override, the iOS 6 GSCapabilities shm file, Caches/Snapshots (restore creates it). No primed state and no
// Setup skip: the app keeps the overlay across launches (main.mm), so first-boot work happens once.
// enable-dylibs-to-override-cache is left to ios-user --gl on|off; fake disks etc. to kern/seed.cpp.
// No Bluetooth controller is emulated (BTServer finds no serial port and exits; MobileGestalt "bluetooth" is false).
// iOS 7.0.x wirelessproxd still calls -[CBCentralManager stopScan] on every screen on/off, and 7.0's CoreBluetooth
// then sends on its never-made XPC connection (sig 11, relaunched each time). Disabled through launchd's own
// overrides database, as "launchctl unload -w" does; other entries are kept. 7.1's CoreBluetooth checks first, so
// only 7.0.x. Run at package build and on every boot (overlays made before this existed).
bool launchd_overrides(const std::string& rootfs, const std::string& ov, std::string* err) {
    @autoreleasepool {
        NSString* sv = [NSString stringWithFormat:@"%s/System/Library/CoreServices/SystemVersion.plist", rootfs.c_str()];
        NSString* build = [NSDictionary dictionaryWithContentsOfFile:sv][@"ProductBuildVersion"];
        if (!([build hasPrefix:@"11A"] || [build hasPrefix:@"11B"])) return true;
        std::string d = ov + "/private/var/db/launchd.db/com.apple.launchd";
        NSString* f = [NSString stringWithUTF8String:(d + "/overrides.plist").c_str()];
        NSMutableDictionary* o = [NSMutableDictionary dictionaryWithContentsOfFile:f] ?: [NSMutableDictionary dictionary];
        if (o[@"com.apple.wirelessproxd"]) return true;
        o[@"com.apple.wirelessproxd"] = @{@"Disabled": @YES};
        if (!mkdirs(d, err)) return false;
        if (![o writeToFile:f atomically:YES]) { if (err) *err = "cannot write " + d + "/overrides.plist"; return false; }
        return true;
    }
}
static bool make_overlay(const PackageOptions& o, const std::string& ov, const std::string& rootfs, std::string* err) {
    if (!mkdirs(ov + "/private/etc", err)) return false;
    if (!o.gles_override.empty()) {
        std::string d = ov + "/System/Library/Frameworks/OpenGLES.framework";
        std::error_code ec;
        if (!mkdirs(d, err)) return false;
        fs::copy_file(o.gles_override, d + "/OpenGLES", fs::copy_options::overwrite_existing, ec);
        if (ec) { *err = "OpenGLES override: " + ec.message(); return false; }
        ::chmod((d + "/OpenGLES").c_str(), 0755);
        // dyld loads the override instead of the cached OpenGLES only while this switch exists (ios-user --gl off removes it).
        std::string sw = ov + "/System/Library/Caches/com.apple.dyld";
        if (!mkdirs(sw, err) || !write_file(sw + "/enable-dylibs-to-override-cache", "", 0, err)) return false;
    }
    if (!o.gscap_plist.empty()) {
        // GraphicsServices shm file: u32 LE length + binary plist (nothing creates it under ios-user).
        @autoreleasepool {
            NSData* x = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:o.gscap_plist.c_str()]];
            id pl = x ? [NSPropertyListSerialization propertyListWithData:x options:0 format:nil error:nil] : nil;
            NSData* b = pl ? [NSPropertyListSerialization dataWithPropertyList:pl format:NSPropertyListBinaryFormat_v1_0 options:0 error:nil] : nil;
            if (!b) { *err = "cannot read GSCapabilities plist " + o.gscap_plist; return false; }
            std::vector<uint8_t> buf(4 + b.length);
            uint32_t n = (uint32_t)b.length;
            buf[0] = n & 0xff; buf[1] = (n >> 8) & 0xff; buf[2] = (n >> 16) & 0xff; buf[3] = n >> 24;
            memcpy(buf.data() + 4, b.bytes, b.length);
            if (!mkdirs(ov + "/private/var/shm", err) || !write_file(ov + "/private/var/shm/GSCapabilities", buf.data(), buf.size(), err)) return false;
        }
    }
    if (!mkdirs(ov + "/private/var/mobile/Library/Caches/Snapshots", err)) return false;
    if (!launchd_overrides(rootfs, ov, err)) return false;
    return true;
}

PackageResult build_package(const PackageOptions& o) {
    PackageResult R;
    auto fail = [&](const std::string& m) { R.ok = false; R.error = m; return R; };
    if (o.pkgdir.empty()) return fail("no package dir");
    std::string tmp = o.pkgdir + ".building";
    remove_tree(tmp);   // a build that was cut off
    std::string err;
    if (!mkdirs(tmp, &err)) return fail(err);

    BuildOptions b;
    b.ipsw = o.ipsw;
    b.outdir = tmp;
    b.board = o.board;
    b.keys = o.keys;
    b.progress = o.progress;
    BuildResult r = build_root(b);
    R.stats = r.stats;
    if (!r.ok) { remove_tree(tmp); return fail(r.error); }
    if (r.stats.errors || r.stats.compressed_skipped) {
        remove_tree(tmp);
        char m[160];
        snprintf(m, sizeof m, "rootfs incomplete: %llu errors, %llu compressed files not extracted",
                 (unsigned long long)r.stats.errors, (unsigned long long)r.stats.compressed_skipped);
        return fail(m);
    }
    if (o.progress && !o.progress("overlay", 0, 1)) { remove_tree(tmp); return fail("cancelled"); }
    R.pruned = prune_rootfs(tmp + "/rootfs");
    if (!make_overlay(o, tmp + "/overlay-base", tmp + "/rootfs", &err)) { remove_tree(tmp); return fail(err); }

    std::string stamp = std::string(kVersionLine) + "ipsw\t" + o.ipsw + "\nboard\t" + o.board + "\n";
    if (!write_file(tmp + "/" + kStamp, stamp.data(), stamp.size(), &err)) { remove_tree(tmp); return fail(err); }
    remove_tree(o.pkgdir);
    if (::rename(tmp.c_str(), o.pkgdir.c_str()) != 0) { remove_tree(tmp); return fail("cannot rename " + tmp + " to " + o.pkgdir); }
    if (o.progress) o.progress("overlay", 1, 1);
    R.ok = true;
    return R;
}

} // namespace ipsw
