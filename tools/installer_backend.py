"""The deployed, checked ABI7 preview combination used by this installer."""
import hashlib


PREFIX = 'nx300m-mod/'
MARKERS = ('IPCS_OPEN_DIAGNOSTIC', 'IPCS_SESSION_PREVIEW')
# Match the ABI7 Session build and its checked production wrapper, not ABI4.
PREVIEW15_BACKEND_FILES = {
    'ipcs-diagnostic/lib/smartfilter_ram.bin': '10b2a8d89760f6c82a603c8e432cff90718a46a1410755e5c37dce1a25fabcd7',
    'ipcs-diagnostic/bin/smartfilter_loader.arm': 'be162f0c82b21fb594bb354384ac10f78900650a0ca23fba34210e722cca6c37',
    'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'a52753121bde5baff5e678da690bb32b9566a45e95b5a16ca278a8419b76f5fe',
    'smartfilter-preview.sh': '2c9336dbbf560ddba838e8c4fbb05dc2b374e808147558e2ddb27e7a5c9c36a1',
}
# Current checked ABI7 Session build: texture preview/Still support, 21 S2 hooks
# and the sync/texture-aware launcher. Preview.18 shipped the previous blob.
# After rebuilding Session, update CURRENT_SESSION_BUILD and these four hashes
# from outputs/deployment/smartfilter-session/{smartfilter_ram.bin,
# smartfilter_loader.arm,smartfilter_probe_launcher.arm} plus
# mod/deployment/mfw/smartfilter-live-preview.sh.
CURRENT_SESSION_BUILD = 1495025245
CURRENT_SESSION_PROFILE = f'session-{CURRENT_SESSION_BUILD}-preview22'
PREVIEW20_BACKEND_FILES = {
    'ipcs-diagnostic/lib/smartfilter_ram.bin': '4be38dcabb4c40e400622b2b64a1f1be3d915116f95e33f4c7329ce511a21d62',
    'ipcs-diagnostic/bin/smartfilter_loader.arm': '6864cb502fa148566a0801e1540fdbfd510e9b0a055733e205414674b515bfbf',
    'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'bf76d012359323e50532dafb89181737bd461ed5e12762e31074997d367f9a88',
    'smartfilter-preview.sh': 'a6f513ece803d720ab3c7c9b2f1b9294ab2ad420b221283e8d34cbeb6d0069d9',
}
PREVIEW21_BACKEND_FILES = {
    **PREVIEW20_BACKEND_FILES,
    'ipcs-diagnostic/bin/smartfilter_loader.arm': '23a5df08b09ab87e8500fe4a3a0390e8abe241c15fcf97c45cf4eee715c01171',
    'smartfilter-preview.sh': '60a8397f7119f55183c41ea0d338b7194efaa388162c1e825092a0974079351c',
}
BACKEND_FILES = {
    **PREVIEW21_BACKEND_FILES,
    'ipcs-diagnostic/lib/smartfilter_ram.bin': '4fb4d3346ac8efffc2794bd471cf6f1d3fe973e838f90ede46082017c3a30262',
    'ipcs-diagnostic/bin/smartfilter_loader.arm': '71ed7beb3c97bf1123196b5bd547a8ea2d288192d47e6afd9c02443e5baf143d',
    'smartfilter-preview.sh': '7381a25c8fd990a821ba140ceb25fd78b993fc23c96fa9c1313cb36b3367c4ef',
}
BACKEND_PROFILES = {
    'session-3405865186-preview21': PREVIEW21_BACKEND_FILES,
    'session-3405865186': PREVIEW20_BACKEND_FILES,
    CURRENT_SESSION_PROFILE: BACKEND_FILES,
    'session-3056154705': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'aae455c227b969b043381ee2d9f775b031a68c890bc187e6206f4a6cc8afb801',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '59e70d3eb451959dc0016c170b9c6fe68f47492762ba255782f294e2a4067af7',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'bf76d012359323e50532dafb89181737bd461ed5e12762e31074997d367f9a88',
        'smartfilter-preview.sh': 'a6f513ece803d720ab3c7c9b2f1b9294ab2ad420b221283e8d34cbeb6d0069d9',
    },
    'session-412585188': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'b702bf4810111f387f2e1c5000ec050a20527c530e3b88b5afdb2b949e45c49f',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '31feef7187c8b89293e4bf6c15e1150a3c2c8b9fb8d198ffb834aa3eefed4a73',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'bf76d012359323e50532dafb89181737bd461ed5e12762e31074997d367f9a88',
        'smartfilter-preview.sh': 'a6f513ece803d720ab3c7c9b2f1b9294ab2ad420b221283e8d34cbeb6d0069d9',
    },
    'session-621410374': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '75f42262e80570d7e34007255d39e1884f44f89ea919c9f06b718a403b058117',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '9f35a73facb778955cf18dcfe183bf7eb0db24e995c13e3706889dddcef942dd',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'bf76d012359323e50532dafb89181737bd461ed5e12762e31074997d367f9a88',
        'smartfilter-preview.sh': 'a6f513ece803d720ab3c7c9b2f1b9294ab2ad420b221283e8d34cbeb6d0069d9',
    },
    'session-3009875360': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'd4982f777cd5675f08ebcda55a7048d0b6be91e448377b7feef0bef65a8321a0',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'a5b2ec4ed433e1efdc4251c085232b624f7ea46e52da0cfcff78b6607f64e68a',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'd456b935a0a46beb63642b978a1139cbad31ebeb755acd49bf13a235476f3b13',
    },
    'session-2493868425': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '9a6d71810f10257e5462c54e0ccf3ea0cd878f1bd9572c06220299034c2c7e05',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '78f689f7cf5b6556f38e576666a0573c8d4b961d666695a5fecd0162b023b05b',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'd456b935a0a46beb63642b978a1139cbad31ebeb755acd49bf13a235476f3b13',
    },
    'session-722146952': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '541f1411db26ffba268956f8f880f6d2814f1d69a5885b920e679995b132b2ad',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '572dc407baf2ec55850466eae3e38b996b9658995a058873b9ec9c45b484518d',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'd456b935a0a46beb63642b978a1139cbad31ebeb755acd49bf13a235476f3b13',
    },
    'session-1614107037': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'd2bd0763c531111a2d2a3e94b286950b958e8688399cbe43be92e41f168245d4',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'b8dc6795df65278e0654cd4f0bdd2543e98219be6b4411761d28506eae9ef3cf',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': '21af39556c150c071fda9d684c0182c86d54d100670bf1bab47d2248f188028c',
    },
    'session-1121137627': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '1e685320613625c672cd2b3c59e62ff6c682695266141a3e9c544a7646ed7623',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '88b8ac9a1fd9e75ba35875e3ee1d9cc168ae390a5641793f734821f330f5243d',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': '21af39556c150c071fda9d684c0182c86d54d100670bf1bab47d2248f188028c',
    },
    'session-1342154522': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'e4e9e27d5a0b3a37fbf410420fa96a15da8edbd44151152fbf8f8624a5007855',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'c678143bb1ba91825a7bfbb9ca6bcfba0d46a7e5470962f2038339b11047cb25',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1342154522-admission-loader': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'e4e9e27d5a0b3a37fbf410420fa96a15da8edbd44151152fbf8f8624a5007855',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '18b2a7d83a4c31f51af3766be0ae17964c35a83350536bebd8f798c8853b1b5d',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    # The admission-only loader update leaves the Session RAM image unchanged.
    'session-1342154522-original-loader': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'e4e9e27d5a0b3a37fbf410420fa96a15da8edbd44151152fbf8f8624a5007855',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'cc165e94b4cee24caccf07468d8df50caf4a128520e9719f80621ea222264e43',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-2052110882': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '703748269d527ed7654c90ab953142cbfb5f2ed464c7ab46cab2edf5c3bc0409',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'b0032e6608a8af97aa5dd3947f9389a3289ec00d8ecde6d0570082bad0abbe97',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-367773991': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '7995f6026eb79d5ad5e8ae89fe4492bdade6f4fed50fcb40a6b2c39fa267c250',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'fdf8d3185aa2d617ef9a14a227939ab3e535287adfd25ee7c76eea3dd1ec1cf4',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-218506150': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'dfb25065b1768e4bcafafba78b223ab976f3c859f3140574d82453220c58855a',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'e49b831b8b41a9561f847bea184bc435d79943a94a8b3dbd779286c5e6969c95',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1356396225': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '7c5c072fa8b56f9a1081e81ef8d806365901a26b2b7d7ce34af031d70602df7f',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '4d550aa4f6850ba0d109806619b5f821682d4fcff5916408542a0a20fbee1ca8',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1408428944': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '54f2a788c558b5d9e5c7efc4f15746081c5ae47863390ce30125bb4196b3fbe8',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '31a5a581cb1c4d22a6b3214bec51471439c63414f067f52739648b046ce77bf1',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1321625807': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '7a7406a15599705bbc3f8264da33d680f80e8fdc1f1ebf388a5dbde88ea62f95',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'ca77d9e66b8566d4025af889ef11102c15c05d6d671aba1dfe39e32788e8d8e7',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-3528432107': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '97e09146382a3f7d064a352cb3015b58ccb811015fd2383e6a8d31f86b9aa748',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'ec389095344b2655785f8c7b12f64360de857bba24c5940035ff02370840244a',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1964552350': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'a82b954ddcab3008b73f2be9431cd61100dbe2c81eea015ee2014303aae46403',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'efc525f7d1cd24a02e15615f125d2b83805e65b92b5cbb71368d897825b83842',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-2036863985': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '2e0f9bab42f874afa7cd0a7472274dff9602a9e5c8e3c0361bd3a6df1ac98587',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '92919e7eac60127bcbd069e9ba9e222a59e0d24958af767893203865160fc848',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-1445909638': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': 'c168f27d1174703f3a7c182a4548d2209b1e6780f5390fa7714e1f412bb36635',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'bb5296578a72b7ab4a86b43e4a5ae43edaebbab31ed8dc5a9941b02be3185c44',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'session-3132196471': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '34ea363edf4517e694c2792142efba3af19ace799aba918e241347a7e03131ed',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '6a7b76b9c462502145de5f7c581e96edf767817c926fb00ee49e3588bc92d250',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'daee80a0ead4cd23e79c9cb4ca157c10e612ef4be072273b6d1db3d209886029',
        'smartfilter-preview.sh': 'ce7fa3c23d1928a830fd31e5a6fbdfc2fffb5bddead04d674cc51e529f4f1c07',
    },
    'v0.1.0-preview.16': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '8241ea9e22ab50e71b516f59d5a4332439eb15cb8ab1de8c359640c690e8c7dc',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '69c12eddacab9c8b53acd622f4170f743e58efe8a83fab8bc7c8774cad36e680',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '162e787aeb41f82b4b8c60745681fd30689d933fd3617c9d8f070e8c00c5fd24',
        'smartfilter-preview.sh': '67967412221fbb2b2381565f19fa6fcf6c7aa406891f2e0859d21f6cf822b522',
    },
    # Card build of 2026-12-07: rewrite-S2 launcher, sync-ram fast path and the
    # LUT table cache shared with the panel. Same ABI7 session blob.
    'v0.1.0-preview.17': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '8241ea9e22ab50e71b516f59d5a4332439eb15cb8ab1de8c359640c690e8c7dc',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '999f1df85d4c17b37eeb7d6fa0efaefce09ca52487d25ff7dd2a6aefa417f606',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': 'b4d140324b02f42b639a0ee66b675ed29faab4a8b03e714787cf645723287835',
        'smartfilter-preview.sh': '50e437109551da69e32c2eee9a961781af5a54433e6bae724d0f14565ad55d3d',
    },
    'v0.1.0-preview.15': PREVIEW15_BACKEND_FILES,
    'v0.1.0-preview.14': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '87646888b5a93657bed7f4d7a53195f2ad5b2b4e6687aacf07889baea3f1bd4d',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '1d4b5f28b8593bf0e39467f95f6c0643d11f7bd14870c25fb61e0a79e6c95fd3',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': 'b797cbcd262d4c7713c6524c98442a7332a48e39d3861ee51f20aba01888532b',
    },
    'v0.1.0-preview.13': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '87646888b5a93657bed7f4d7a53195f2ad5b2b4e6687aacf07889baea3f1bd4d',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '1d4b5f28b8593bf0e39467f95f6c0643d11f7bd14870c25fb61e0a79e6c95fd3',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': '60f59139802ccc2c8264db8d9e00826fc379fbf312ad32a7293ec94f6bbec075',
    },
    'v0.1.0-preview.12': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '0421789035ac3fd73a631a08c3e8b1a560135e1fd9256074aad943c91249ebd2',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'e8b94000c6b60ba3b7d52196017190a11e9c2c44928228248bf7d75dfac95f32',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': '4350c21c162276b842cb0c69b9466cce21aecdd5799d2c282fef802ec82610c6',
    },
    'v0.1.0-preview.11': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '674bf2897f66347cdd7332a495fc8a7e34aea30b105de85dead2ae1bb26fee8f',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': 'e1edaddfd147afa6d3f8a1e21d28d204318d4da60fdc092ae53ca83aea16dc45',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': '6170539b4d1c60d472495fcb91432bdb742021d49c5e190df671652f4d6d7915',
    },
    # Frozen from the user-verified preview.9 card on 2026-11-15.
    'abi7-user-verified-card': {
        **PREVIEW15_BACKEND_FILES,
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '63ef3dee420041b64b9ee45df2a0046c95caa7578d7ecc85f41e56c28c8a0d14',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '0ff0348d6a328db8135b1487456bd84b829c353c020d95892ccac1519ffcb667',
        'smartfilter-preview.sh': 'fd5e616069a60453512e188fddcfb833ffc86522614cc62597cc127f62f1f38f',
    },
    'abi7-capture-handoff': {
        **PREVIEW15_BACKEND_FILES,
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '5f669d9325b9d79f8ec2dba1459cda2376119051f6ea72d705098c37afbba991',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '409ed3970c5bc5c69b6eaff939849ac6cb774393c469953c41824fa03d0c7287',
    },
    # Earlier ABI7 live-preview profile; keep it distinct from preview.15 so
    # resolve_backend_profile does not see two identical matches.
    'abi7-live-preview': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '61e8fc1f8d8d9a25bdccb1e42e3a3d5297c1ee6c43be84e7c692eee64458254d',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '6cce90e62c596d11ca3a2e0c532bd7f7bcb4045dbfec4d4dda136fac45fe57a9',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': '6fc627df3ef2bd8579db9163c825ddfd9cb873f54914eb7914742447e37f9e2c',
    },
    'v0.1.0-preview.5': {
        **PREVIEW15_BACKEND_FILES,
        'smartfilter-preview.sh': '22848bb1f34c48d14111facaf0812049879c355491f0e8129dfdd7beb2042bf8',
    },
    # The public preview.4 first-install candidate was built before the zcode
    # wrapper/engine update and must be validated against its own release set.
    'v0.1.0-preview.4': {
        'ipcs-diagnostic/lib/smartfilter_ram.bin': '61e8fc1f8d8d9a25bdccb1e42e3a3d5297c1ee6c43be84e7c692eee64458254d',
        'ipcs-diagnostic/bin/smartfilter_loader.arm': '6cce90e62c596d11ca3a2e0c532bd7f7bcb4045dbfec4d4dda136fac45fe57a9',
        'ipcs-diagnostic/bin/smartfilter_probe_launcher.arm': '19c9b2d8150baa29f4d2b287331b0450ff5d429364d5f2e2a973eb9fecb4e632',
        'smartfilter-preview.sh': 'dd6dc0d62757ca6a1821783a2e2071d5d7d5a9b212fdcc4fc55f03206d11f357',
    },
}
BACKEND_BUILDS = {name: 3392396409 for name in BACKEND_PROFILES}
BACKEND_BUILDS[CURRENT_SESSION_PROFILE] = CURRENT_SESSION_BUILD
BACKEND_BUILDS['session-3405865186-preview21'] = 3405865186
BACKEND_BUILDS['session-3405865186'] = 3405865186
BACKEND_BUILDS['session-3056154705'] = 3056154705
BACKEND_BUILDS['session-412585188'] = 412585188
BACKEND_BUILDS['session-621410374'] = 621410374
BACKEND_BUILDS['session-3009875360'] = 3009875360
BACKEND_BUILDS['session-2493868425'] = 2493868425
BACKEND_BUILDS['session-722146952'] = 722146952
BACKEND_BUILDS['session-1614107037'] = 1614107037
BACKEND_BUILDS['session-1121137627'] = 1121137627
BACKEND_BUILDS['session-1342154522'] = 1342154522
BACKEND_BUILDS['session-1342154522-admission-loader'] = 1342154522
BACKEND_BUILDS['session-1342154522-original-loader'] = 1342154522
BACKEND_BUILDS['session-2052110882'] = 2052110882
BACKEND_BUILDS['session-367773991'] = 367773991
BACKEND_BUILDS['session-218506150'] = 218506150
BACKEND_BUILDS['session-1356396225'] = 1356396225
BACKEND_BUILDS['session-1408428944'] = 1408428944
BACKEND_BUILDS['session-1321625807'] = 1321625807
BACKEND_BUILDS['session-3528432107'] = 3528432107
BACKEND_BUILDS['session-1964552350'] = 1964552350
BACKEND_BUILDS['session-2036863985'] = 2036863985
BACKEND_BUILDS['session-1445909638'] = 1445909638
BACKEND_BUILDS['session-3132196471'] = 3132196471
# The 2026-12-07 card kept the 2026-12-06 session blob, so the blob's build stamp
# is still the one the installer must report for this profile.
BACKEND_BUILDS['v0.1.0-preview.17'] = 1720589526
BACKEND_BUILDS['v0.1.0-preview.16'] = 2155741181
BACKEND_BUILDS['v0.1.0-preview.15'] = 3340460261
BACKEND_BUILDS['v0.1.0-preview.14'] = 3764882799
BACKEND_BUILDS['v0.1.0-preview.13'] = 3764882799
BACKEND_BUILDS['v0.1.0-preview.12'] = 578882475
BACKEND_BUILDS['v0.1.0-preview.11'] = 3580398190
BACKEND_BUILDS['abi7-capture-handoff'] = 345225401
BACKEND_BUILDS['abi7-user-verified-card'] = 2965073795


def resolve_backend_profile(read):
    try:
        hashes = {name: hashlib.sha256(read(PREFIX + name)).hexdigest()
                  for name in BACKEND_FILES}
    except (KeyError, FileNotFoundError) as exc:
        raise ValueError('Session 预览后端资源缺失。') from exc
    matches = [(name, files) for name, files in BACKEND_PROFILES.items()
               if files == hashes]
    if len(matches) != 1:
        raise ValueError('无法识别 Session 预览后端版本。')
    return matches[0]


def verify_backend(read, files=None, profile=None):
    """Read through the installer's safe path checks, or a staged update view."""
    if files is None:
        if profile is None:
            profile, files = resolve_backend_profile(read)
        else:
            files = BACKEND_PROFILES.get(profile)
            if files is None:
                raise ValueError('未知 Session 预览后端版本：' + profile)
    else:
        if set(files) != set(BACKEND_FILES):
            raise ValueError('Session 预览后端文件集合不完整。')
        if profile is None:
            profile = next((name for name, candidate in BACKEND_PROFILES.items()
                            if candidate == files), 'card-manifest')
        elif profile not in BACKEND_PROFILES and profile != 'card-manifest':
            raise ValueError('未知 Session 预览后端版本：' + profile)
        if profile == 'card-manifest':
            if files != BACKEND_FILES:
                raise ValueError('Session 预览后端与当前构建不一致。')
        elif files != BACKEND_PROFILES[profile]:
            raise ValueError('Session 预览后端与声明版本不一致：' + profile)
    runtime = read(PREFIX + 'runtime-files.list').decode('ascii').splitlines()
    if len(runtime) != len(set(runtime)):
        raise ValueError('运行文件清单存在重复项目。')
    for name in (*MARKERS, *files):
        if name not in runtime:
            raise ValueError('Session 预览运行文件清单缺失：' + name)
    for name in MARKERS:
        if read(PREFIX + name) != b'1\n':
            raise ValueError('ABI7 Session 预览选择标记缺失或错误：' + name)
    for name, expected in files.items():
        if hashlib.sha256(read(PREFIX + name)).hexdigest() != expected:
            raise ValueError('ABI7 Session 预览版本不匹配：' + name)
    if profile not in BACKEND_BUILDS and profile != 'card-manifest':
        raise ValueError('Session 预览后端没有对应的 build 记录。')
    build = BACKEND_BUILDS[CURRENT_SESSION_PROFILE] if profile == 'card-manifest' else BACKEND_BUILDS[profile]
    return {'profile': profile, 'abi': 7, 'build': build, 'session': 1,
            'timing': 0, 'calltrace': 0}
