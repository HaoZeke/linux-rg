# Maintainer: Jan Alexander Steffens (heftig) <heftig@archlinux.org>

pkgbase=linux-rg
pkgver=7.3.10.arch1
pkgrel=1
pkgdesc='Linux kernel for linux-rg machine profiles'
url='https://github.com/archlinux/linux'
arch=(
  x86_64
)
license=(GPL-2.0-only)
makedepends=(
  bc
  binutils
  cpio
  gettext
  glibc
  libelf
  libgcc
  openssl
  pahole
  perl
  python
  rust
  rust-bindgen
  rust-src
  tar
  xxhash
  xz
  zlib
  zstd

)
options=(
  !debug
  !strip
)
_srcname=linux-${pkgver%.*}
_srctag=v${pkgver%.*}-${pkgver##*.}
# Carry series, in apply order. Dropping a patch is this one line
# plus its sha256sums and b2sums entries.
_patches=(
  0001-bore-cachy.patch
  0003-bbr3-zen.patch
  0005-v4l2loopback-pf.patch
  0006-ddcci-driver.patch
  0007-block-cachy.patch
  0008-adios-cachy.patch
  0009-asa-sched-router.patch
  0013-sched-migration-cost.patch
  0016-cpuidle-teo-default.patch
  0018-cachy-mm-ratios.patch
  0035-tcp-bbrrg.patch
)

source=(
  https://cdn.kernel.org/pub/linux/kernel/v${pkgver%%.*}.x/${_srcname}.tar.{xz,sign}
  $url/releases/download/$_srctag/linux-$_srctag.patch.zst{,.sig}
  "${_patches[@]}"
  rgx1gen11.config
  rgam5terra.config
  rgSURFLat.config
  rglat5340.config
  os_linux_rg.png
  asa-router
  asa-router.service
  80-linux-rg.preset
  50-linux-rg-grokos.conf
  80-linux-rg-grokos-sessiond.conf
  rg-terra-power
  linux-rg-check-lib
  rgam5terra-memory-check
  rgam5terra-nvme-check
  rgam5terra-thermal-check
  rgx1gen11-ax211-check
  rgx1gen11-memory-check
  rgx1gen11-pstore-check
  rgx1gen11-idle-check
  rgx1gen11-gpu-check
  rgx1gen11-sof-check
  rgx1gen11-nvme-check
  rgx1gen11-hibernate-check
  rgx1gen11-hibernate-image-size
  rgx1gen11-hibernate-image-size.service
  rgx1gen11-s0ix-preflight
  rgx1gen11-s0ix-tool-sync
  rgx1gen11-boot-check
  rgx1gen11-live-check
  linux-rg-dkms-skip.conf
  rgx1gen11-iwlwifi.conf
  rgx1gen11-btusb.conf
  rgSURFLat-iwlwifi.conf
  rgSURFLat-btusb.conf
  rglat5340-iwlwifi.conf
  rglat5340-btusb.conf
  51-linux-rg-net-rglat5340.conf
  51-linux-rg-net-rgSURFLat.conf
  51-linux-rg-net-rgam5terra.conf
  rgam5terra-nvidia.conf
)
source_x86_64=(config.x86_64)
validpgpkeys=(
  ABAF11C65A2970B130ABE3C479BE3E4300411886  # Linus Torvalds
  647F28654894E3BD457199BE38DBBDC86092693E  # Greg Kroah-Hartman
  83BC8889351B5DEBBB68416EB8AC08600F108CDF  # Jan Alexander Steffens (heftig)
)
sha256sums=('42d0e97a7573f377b98f372b69a71c4e7551c9694937917134f076d4961030a1'
            'SKIP'
            '5ef4ab6dbfb48dcf58a43f61c560d94b2c6ad3358aa200bcadd90f9388141305'
            'SKIP'
            '0c3d2d005f97ca13637752a7d1496646b8082eb7041e9e4e1f2d535d56ed6d9a'
            'be96f2d7e0fad8e4edc950641d727a494e75d3e664034c4c5a722fd5e3f3371b'
            '19faf306b7a90f198e58ab39fa13b0b674843f11473275d86cf93757ab4db11f'
            '428f76f69cdc5e16fdfb8eecd3bc2b7048f45fa566cec0be20a017448b95e833'
            '9855d5c48e747bebebcfad1bbe8976d2a3ac985686fda76562bc932c43df3ba7'
            'd4d91f4734b4af27f85f767ed5318c880c0cbf77f0844d9029ece33966bbf2b8'
            '1a05228c9b253b6248cddbaa57460bafa4d87d98a4b33e5caba9cc17544d2ee9'
            '22d44216db96677500ce648f246690fb599e208659bec315331bc5e314abbdb7'
            '70f173e5682f791e2c2c7974fe46cb36c3247e770de664b238a6786c20c22c9c'
            'ebe535a80ad955fa0e787a689b15a4e9bd391246d7b369eca42fa4c2bb4c8956'
            '824e94974caad26c7af0722e1dd121a7e174335ec8a325ffd6e134bb8a4959e9'
            'b44d59c3942422402998008661457f59f6c89c760feca5818d22e70e06b36535'
            '55a5a57467a8bd87f23ea2ccb06d3159fa40d29455025c4ec8f5df9cd74a8ce1'
            'd90c81bbe29707cc3cfcb4c3936f1631d600b9f3a12a3cb497f1f889f0abd568'
            '4d47dc920163feb50e665028e7bd22437038bf36e356210e64c29905411d24d9'
            '72a8dcd7d2fb934152a4608641abb2638dbedbf41a4ab614be227f1752384e1f'
            '70a864c02122d8742dd850c8b2299de23657baf614f34a9fd41f3f09f9ced69b'
            'e6f4bf66ed96fd0f98635d1bc4fe342eea278edf6f43068fe416e778e3e1fa9f'
            '9e1da6ad76ac419bc08fddd80aa0f584d66015247e59c228680aa6d510d6e338'
            '679db61df802494e7df6a86600d8c205cd49a58f7ac19097a5d0aaf66af84faf'
            '50c578bd558d3c32def5cd6d4c84d49356d83e54b00415b5584529d0a8a3b9d9'
            '61d09bad4bf124fe047cf7d2afeb0d10460761f7f80b3fb985cd7bbdeaec0a2c'
            '00d6073ab0bae27a2f4912b7ede0716508d554f6f456acb9b0f643e29370610c'
            '37f5fe7d4e6ce9fed8ccd9ed66c7747aa96b14104c95a9496fe8a3bfb024417a'
            'b5a26303bc3cf9f5f274395301754db029de8fb27db8327160ae10651a313c25'
            '4f502354bda160f38d3fc3efdea36c173847d41507e96c11e4add64c9fccde02'
            '3f9ee7af3e57b941d9b2c1619e03543b9b0b8aa7d5ddce87bb0e56a17a72fb51'
            'c2e1d4bf2216edc5a2c094f03f0753fb8265d7e7cc173c72b1a26bcbef6f91a5'
            '59fa8daba444dba2982f3c0c54c16ec56c43be43d2e8942269c60766afbef88d'
            '51ac743798882f771eb5b3293e12a3c4216808dafb388ced2f9e58948ed23fa0'
            '137e509c0772322297001fcad94df1d1f6f80b3261e6486e571e4dd52ce93900'
            'f1508373a17dd644a68f6e0ec9569c32a3a40e5a0e655f95aca0ab0d2270b7e3'
            '3280e8c75c312a965900615211f66b2ccf8d031107f238e34f3fab1376637ea6'
            '3c05fcb6c82aa4d98097455e4b7416592d8b9a4636c35c72a163990f484ca3e4'
            'ea33da5db83296ee3313a060b746e11c184fbb3b60cfe5f5d52fe6d87523ae75'
            '99737bbda3820841aa904a95599cd126a974de262e340dca231b9b8cf8a4758c'
            '8c3aeff5ae229526346a8ad5aad5e2d8c05e1e2ad49b8d6694a422acdd5d0658'
            '63a20745ab5033adc7aec9b814c8fac60036e3d22c08101e145d9d86a68e1174'
            'c3e9a79144648b000ab2572fd935c7627cd626ef6150c6afaf2d9e77667c6f6b'
            '25a1778b9101b7d8152855a82db63cdaf517c395275b31ada20f146038dadff6'
            '272b50159134b7530a76ca42a16d0a4faf6c879348d14d1acac62068513d55f1'
            'eb14f84910f2184ddd78831bac8b7df60d483f1379be01a8db653429257e6f83'
            '771f1f05390143df0c5a921f939ebe53f957becadb1ac9b7405f1fbe09178a30'
            '5e44e52c04684465894117a4bbbeb1b278331fc0e99202abe10910621f901f51'
            'c9d5e39e34874b6498df1faca7699b45672a2c8cb62444a7f277a7d59081f26a'
            'b9087c0fcdbdc74883c06930db7c43d277c3ffb99cc7f95cb4e5627db9268451'
            'd6730fced60e78998d990207d399b3487daf058db3b9e5a2b27aa833133d4560'
            '83892a0c30060320ac205df9f9ca48a5a1b12387139cacc24c5a9299734e8944'
            '2135df238020218e5f739749d890d8ebfd84c7fa2289be002be66a41773eba21'
            'e160ee4a69b5695252ef4847a3ae8aa1070e36eb1b97ad2c1e68e894c34f79f9'
            'ff29e5618ea5100bd7938b0da57edcce340f9202773a9ae1f07c62c8e6fcf5d3')
sha256sums_x86_64=('2c2c01664b1ad474413a9c1ba1df1c27d59d099905defa31c2db4eaf215b3433')
b2sums=('85a6e43a858680c26554ec38459a12e7d87baa6c0c2a8e91e3ea596ec0b5f763ef54812702cb25b5f46284c5060f5e3c927068c974d8fdf0c2ccac9b55033b68'
        'SKIP'
        'a3380946d2ac58f5c272a4599522505c74bdf5c0e5040bd485bf4d0affe111a5d31ff9dc19e35b7becda12e6b680e37b8d5f49b1642b358de8749c1c89b38aae'
        'SKIP'
        '43882206cf9de237ff00c02a28d41843f77fe03432f723023bbb38c59f7e7944513d2448f7ffbf0986b99f6e171a04dd20ec6fad1a0353d14081d8435e2d582f'
        '8b9062de03b49e42d22701dee3cab236a17d4f88bc019bc3bd1e0f5bc026ef63c6b27bacb7a5f5e38ae5c555a9fe5d63b02ccb3165237261664ba821d44601c8'
        'eff4867ad1eeb55d4d8a3cb43f2ebd0b31cec2ec057162377c2abc274c55adcd7998c79c1d641772cb97be0c7fd401115e1df943b2cc4a49593a2ddce561dc19'
        '1d16564bda60989a20c0dfb88d32ae76547bc2e78cfa895844c5be591893d701665d62bd9c5620c4a502b6757a18501619dc95cde2850c4332eebadc1c888a2d'
        '784e7dc3417867b61bec8dd3d6745f3f2a525d22aae8a52038d17241647887fdfde874171c91bd624f9874ad385cf67ca2b3977fbf832070f47e52e672cdd237'
        'f05cb69cbc48b7a4dc77d9105b37b6e096ee6c2c627c674f8278453d4c7894180b8d183d3f9de2c481a1ca8d547f97738efe8ad639e2a2806bc83fc2e2a929a4'
        'dffee896c5cc1d4b1d38d98be75f0af223cdb353207466b2da62bae0f5d62b7c36e9c19ef72ddc8c391a0259aabda81f2d40e917372bf9269ce4d214832f1132'
        '672a1af37c23ec9494145d04e8c755713d7438d10608852e7ec1a32c14229ad2e94e53697b7b891b6039871ae5ce0ac05c6660eff0c868e0c6ee33d5dc848b07'
        'd15aab2d06223b62ba4a675f626539e6b75632cb5ba6820ba71fd2298dd9859eb4d83d614e44504e75f1aae4f6a78f1d8ef9f4f1eb135f79a5cd688fc4ce1253'
        'bdb715c888f6d9a2b319aaf282a2334a72438d6ae90f118ecbab52e83456c43dc2939e30c7441071dd5e29dd30eab9b78faecfcdd45d0394d9b27e06f6312008'
        'f5dbb13bcf1fefbf38cc604259dd69104a17175641a89b107e8357e597ebd34e47e31b7ee2d7a378c680b333bb181a86f7b70b8bc81ca74ac7118c9e7a3ccb0e'
        '4ea93678ae6b2f28cc0f4199492b042228a9f2870edcee249962c52e5276333bcd886b6077c5095070bac91a9ba13362fcd01904b10d81b29c7590c7545f4b26'
        '50c470ee134d22d7a34a3886bfefeb6175cff376561bf4748a46a1723fce8c92e5c4ec352d2f6b8301d5e7d07a02cf63e2aae9f5b40232e21a2df27e238ecb3b'
        '1b980b02120fa547181f511df4bdc624b27e56dc30954687e63698089e5f909039c3088cf5284e48e9c7ff79f87e42a1837cba80946b38d1b182eb0ed5fafa6f'
        '7419a431b5a2477dfb08d760fe0fb3886c1a506b1ea8acda6a34c631b729acabe8a9eb1e9336ac8ff6a1b27f02afe99c3d175614a6e8751de7ee9186e64aefc5'
        '064a62fc3b63c501cf369e65fb0d9e89d1e87348f373051f37c3ed23630fd77b2b90efc351c2a37663be18d488e623b19e3f25b4922343ab4cfe937224938d93'
        '6373ca69e28c2ad6ed358f5112b270d2882bad57b75850bb517628bb0a1885576be7ac3f818f6bd6c124c96b39bea9f2782b316c9fcc65e43e2b88da7660bf0b'
        '444dec9cb091161f946e9812497dfcadb9df3044b6074b0cb716ba63a6740046d5a245978dca1c58966b3e39828c6a39cfaadd2027f028abc8f49dfc3048fa64'
        '6b91287d917c2b192712d90548010ddcadad4c0b3c927916827a44d955f797eadef27daf806053570ae59201558199599a0aaffe93a353422d6e3a5d57211437'
        '5de509332b5706b384762321e37d4129e444fe3beb183ae772efea1b22455083c765e107ca74410eb0f282346d87c98ecb1a1b997ca5a7afd339fe6ec1811e5f'
        '268f2f0274be974e5deb544a9c014477afd89974ae1bdb25445718c71c4033b324d89663badb0e718e040b7feb509d170da7eeabcb9016391a92feafae61de33'
        '1f0d6cea348f43cae33829779e31658e2082d721ec2b999b5a681cf601536025f9a99db6ee6f112551ecbea994b99d4be07cf8b2e525cf2552ec3e1b26e91b44'
        'c0b1c96e92b9165f20507f2380330017abf027d76cbc4f2ebae3944d83a0d3a3a0aa99d67d6196581687432ac08f105898f97d616890660f753aa89e4a1c4e4d'
        '5883d71003e573d4397f7ff0cac36582f59b3bc315ed02e8f42558c25748248d3c86a60380ed084e98419872bf1bd9754651f9b5b25c9a9bc43abe6652d53746'
        'b6854aa78d735aeabb186ff0913e7240eee2a1b60d5303136097b3925c3af261442335b97b4026246fb4fc58bd41dba58f0fe79542371e980cf127e45ef2a35b'
        'd388bdb3aa6bb4dcd581cc1d102dc3f86c5a4cbf439de408248bbf8ca82c0263521c60201d70c020b755e5a2130d61a741779b2bf7667d88c3cc66ade8ee75c2'
        'af9603b8f649cb23128617c78eff1b83f4908e8ac4d96b45ef6833fcc41bdfd90ef6d5db7e4cba8f620c01ab6626ba537bade41062dc03f61e91f50dc2abafcc'
        '9436b2df8fc1c2dd56b2f256831c1d410e3e7290614d9261a4258010f52dfb3331cb6eccf79e34c89c393b5da36dcece3a72165a8dd44b47d380946445b7f5f8'
        'a27bbf34f2b12ea77ec33656645d42d8df18230f698e8e8c6b0ac7e6c1b2cd7dffb0ad5f789504b127de74cfe2587e6d57e793afc920f59ce3870c81e8b16101'
        '246474dc0c3013e194f7430be060d672ffb45badf6ebe5985bdc259a5c9ac88677db5201e0b200826fe77a992a10de1fcf46cfaf3af48d557ac00eb1b4b1cbc1'
        'c11d0b0adfb4a26206c4dcfb088d370c66658aa7366890c942e79ff688be34afdcc41718015093345725bf5ba80f9103bc3da7f25d2db9a8644cf4b1d362a272'
        'ea9ddeab7b11a0cfd76a5411c802bab40b9cf49782630698a0ebdafc4ab75fb099edb8da9b78af5e4f602d9271c39d215c5b0428be9760f25654c992fdc4b8ae'
        'aed7cb10932e69f0ad5638a9ab30b6dc0ee7409d8b1396280596c97f6ab5dff6682fed8cd7e12b1581370b557a959abea9f0a5e8a93e5754d61567a2bf69e908'
        '06b781ccc86ce9754a2fd5578e7b030f0e2527dd39398016e8a10f82dcb9fecbae448f025ca37b4fc5fb30fa5752f88232a24c6e00ecbcd1bf38238995a40aba'
        '98c251ca930db3fea81e264a71ba01042a760ed6dee1c9912cd75f0ad153f339a524423addaf084439c7ff0a8877862be6392e0e3d07f7c759ad0abb9a1ee921'
        '9f8a4de0a246894ecef55637f6c7d13aa01b37f03a92e0b5647e0dae7e16ec3d8a3faeafd907d8455ecd1a6dfd2b59efbb8a1572aed5a7a7084812e76418abb5'
        'b471180bd622c0a6069b19505b29ac95bfad0f43ca01f5bed5765c11830a8ef75f93b5506b198a16422fe3c8263fc31150a067a336bcbf92224f846ed121614d'
        'be92f29175cc6e186680764b74eafd2f803d202414e92e96ca40924b75a976dd2c076f43c3b16d78cc5f33ced7cb36b7d72b268b4ffc529a5ad768206df78415'
        '5d726d47499f40e4c1e5ca2f2c9c6eece1e032070a31bac780b40ce894457b43a1dd370a90b69f3ac0f7d3c3c3a23e502e4ea48576c6ba1915b7f64212fb96a0'
        'b669559481a9d7bf07bf6a7b192f45a4126ff9384618db2a6862807d778da01d3f81832a61b3cde354e4ff49b4f03471c1d01315173714a34935e403553b4c63'
        '7531daae38358fb62b066843a01b8150479acdbeac8b191b735f7027c55a3da2d46e9cdefd34760e3d8382ee7b2fe06e202e6493a47a6d7ba40f13d55877ec5d'
        '0117f8ce0e4373613e872706d8aa9e4a9dcbf94a0a7f9c95d162d07eb7aff7b3c3a4b95fbfd80d26d254dac66dd6b3a93b1d0fac299dce065e008a51aa665ac7'
        '97626e88f0449d285cf9339d410f2aaea0c493e616792f5dd4f159d77254c36917a872de15f1dd31e7ab77fef794d7a5f53f33e5d56bd058492ae9535fb7b32d'
        'fef00b78f93e23cbecd49761e5cbafddeb6b344e4a2e81dcbe72f25ec0602e7f09d68ea12f92dcbbd835e60f779f6a978de5681695613c7688713865a960c104'
        '18920cecb8487b06dc67651b37fb1b6cab0fb0ee9d4bfeb6a170070e2a77c9bdc4bc378291558e6e721e3006cec5a9d4756a96bfce8de7a77c648a1d46d5643a'
        'e9003d1b0ed94288aa98f8c0da69e2cc4f054902180e9d39389026acd3c34e13ae3d51b87380106239389dadf52e9f3b1183ebc49b44a77287f7d1c6dd230cfa'
        '793b7bb2e30be1714aa006c454cf6eda3084e2d07f3eece34556323b2277fde1b64246b32461f1343dc4c033f108869aa35495669009d3a0f321a5b4d118f671'
        'fd299b281cd739756f7650585c55e8144ad5b1067232e272f6e89580a0ff99bc51d5cc6c8c21539cb8256ce90aa43d7a3ce90b2a5366ad577f303209d6665c9e'
        '77c1ed2f06c892ec3aa66c6bb55ea46fa308390905cde33417427a4750e712571d90eaf501ceb56ebdbea6cb3bbc782f44225c2e2d00aa2707bf88d5e901c3c4'
        '27f4a06618adca57d64c8a9f8f20a6909d96d3d89e4f38419e0f0fd940308c27412cfac190b5d5d724b5d0fc11e3c7479670f89585cd0fb17fc2e73bd775503f'
        'eff9fd360fcf2299deea61132a10818f7a674811fbe74848bcb405773e97e8dee5db2aa1ad1b2681504ea0a6e78e10e209522f42754ea7f84294832b12330c16')
b2sums_x86_64=('db102f8eb818053f009ad885c279c06820c78d26683fcd3bf23bd4eeb4ae5395b75592ff2f4d7ab44728d943a5542272f1677be1ddf930c4759b8c24f1be77ba')

# https://www.kernel.org/pub/linux/kernel/v7.x/sha256sums.asc

export KBUILD_BUILD_HOST=archlinux
export KBUILD_BUILD_USER=$pkgbase
export KBUILD_BUILD_TIMESTAMP="$(date -Ru${SOURCE_DATE_EPOCH:+d @$SOURCE_DATE_EPOCH})"

_linux_rg_apply_path_remap() {
  local map_path
  local map_paths=(
    "$PWD"
    "$srcdir"
    "$startdir"
  )
  for map_path in "${map_paths[@]}"; do
    [[ -n $map_path ]] || continue
    export KCPPFLAGS="${KCPPFLAGS:+$KCPPFLAGS }-fmacro-prefix-map=$map_path=."
    export KCFLAGS="${KCFLAGS:+$KCFLAGS }-fdebug-prefix-map=$map_path=. -ffile-prefix-map=$map_path=. -fmacro-prefix-map=$map_path=."
    export KRUSTFLAGS="${KRUSTFLAGS:+$KRUSTFLAGS }--remap-path-prefix=$map_path=."
  done
}

prepare() {
  cd $_srcname

  echo "Setting version..."
  echo "-$pkgrel" > localversion.10-pkgrel
  echo "${pkgbase#linux}" > localversion.20-pkgname
  local linux_rg_profile=${LINUX_RG_PROFILE:-rgx1gen11}
  case "$linux_rg_profile" in
    rgx1gen11|rgam5terra|rgSURFLat|rglat5340) ;;
    *) echo "unsupported linux-rg profile: $linux_rg_profile" >&2; exit 1 ;;
  esac
  echo "Using linux-rg profile: $linux_rg_profile"

  # -F0 rejects context that does not match. Stop at the first failure
  # so a later patch cannot land on a half-applied tree.
  local src arch_patch
  arch_patch="linux-${_srctag}.patch"
  echo "Applying patch $arch_patch..."
  if ! patch -Np1 -F0 --batch --forward < "../$arch_patch"; then
    printf 'failed to apply %s\n' "$arch_patch" >&2
    exit 1
  fi
  for src in "${_patches[@]}"; do
    echo "Applying patch $src..."
    if ! patch -Np1 -F0 --batch --forward < "../$src"; then
      printf 'failed to apply %s\n' "$src" >&2
      exit 1
    fi
  done

  echo "Setting config..."
  cp ../config.$CARCH .config
  local localmodconfig=${LINUX_RG_LOCALMODCONFIG:-1}
  local lsmod_snapshot="$startdir/$linux_rg_profile.lsmod"
  if [[ $localmodconfig = 1 && -s $lsmod_snapshot ]]; then
    echo "Applying $linux_rg_profile module allowlist..."
    # Its oldconfig asks for each new symbol on a terminal; at the end of the
    # input it takes the default.
    make LSMOD="$lsmod_snapshot" localmodconfig </dev/null
  fi
  echo "Applying $linux_rg_profile config..."
  while IFS= read -r rg_cfg; do
    case "$rg_cfg" in "") continue ;; esac
    if [[ "$rg_cfg" =~ ^\#\ CONFIG_([A-Za-z0-9_]+)\ is\ not\ set$ ]]; then
      scripts/config --disable "${BASH_REMATCH[1]}"
    elif [[ "$rg_cfg" =~ ^\#.*$ ]]; then
      continue
    elif [[ "$rg_cfg" =~ ^CONFIG_([A-Za-z0-9_]+)=(y|m)$ ]]; then
      if [[ "${BASH_REMATCH[2]}" == y ]]; then
        scripts/config --enable "${BASH_REMATCH[1]}"
      else
        scripts/config --module "${BASH_REMATCH[1]}"
      fi
    elif [[ "$rg_cfg" =~ ^CONFIG_([A-Za-z0-9_]+)=\"(.*)\"$ ]]; then
      scripts/config --set-str "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    elif [[ "$rg_cfg" =~ ^CONFIG_([A-Za-z0-9_]+)=([0-9]+)$ ]]; then
      scripts/config --set-val "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
    else
      echo "unsupported $linux_rg_profile config line: $rg_cfg" >&2
      exit 1
    fi
  done < "../$linux_rg_profile.config"
  make olddefconfig
  # A line of the overlay that is not in the result means a missing tool or a
  # changed dependency. Without pahole, for one, the schedulers of sched_ext go.
  local dropped=0
  while IFS= read -r rg_cfg; do
    case "$rg_cfg" in
      "# CONFIG_"*" is not set") rg_cfg=${rg_cfg#\# }; ! grep -q "^${rg_cfg%% *}=" .config ;;
      CONFIG_*) grep -qxF -- "$rg_cfg" .config ;;
    esac || { echo "$linux_rg_profile.config: olddefconfig did not take: $rg_cfg" >&2; dropped=1; }
  done < "../$linux_rg_profile.config"
  (( dropped == 0 )) || exit 1
  if ! grep -q '^CONFIG_SOCK_CGROUP_DATA=y' .config; then
    echo "CONFIG_SOCK_CGROUP_DATA dropped after olddefconfig" >&2
    exit 1
  fi
  if ! grep -qE '^CONFIG_NFT_SOCKET=[ym]$' .config; then
    echo "CONFIG_NFT_SOCKET dropped after olddefconfig" >&2
    exit 1
  fi
  if ! grep -qE '^CONFIG_NETFILTER_XT_MATCH_CGROUP=[ym]$' .config; then
    echo "CONFIG_NETFILTER_XT_MATCH_CGROUP dropped after olddefconfig" >&2
    exit 1
  fi
  if ! grep -qE '^CONFIG_CRYPTO_CRYPTD=[ym]$' .config; then
    echo "CONFIG_CRYPTO_CRYPTD dropped after olddefconfig" >&2
    exit 1
  fi
  # The routing helpers' network stack. A snapshot taken without the tunnels
  # and policy rules loaded lets localmodconfig drop these; refuse to build a
  # kernel whose network planes would come up dead.
  local rg_net_opt
  for rg_net_opt in NF_TABLES_INET NF_CONNTRACK NFT_COMPAT NFT_CT NFT_REJECT NFT_REJECT_INET \
      NFT_FIB_INET NFT_NAT NFT_MASQ NETFILTER_XT_MATCH_COMMENT NETFILTER_XT_MATCH_OWNER \
      NETFILTER_XT_MATCH_ADDRTYPE NETFILTER_XT_MATCH_CONNTRACK NET_CLS_CGROUP WIREGUARD \
      VETH TUN IP_MULTIPLE_TABLES IPV6_MULTIPLE_TABLES; do
    if ! grep -qE "^CONFIG_${rg_net_opt}=[ym]$" .config; then
      echo "CONFIG_${rg_net_opt} dropped after olddefconfig" >&2
      exit 1
    fi
  done
  local module_count module_budget
  module_count=$(grep -c '^CONFIG_.*=m$' .config || :)
  case "$linux_rg_profile" in
    rgx1gen11|rgSURFLat|rglat5340) module_budget=${LINUX_RG_MODULE_BUDGET:-1500} ;;
    *) module_budget=${LINUX_RG_MODULE_BUDGET:-0} ;;
  esac
  if (( module_budget > 0 )); then
    echo "$linux_rg_profile module config count: $module_count / $module_budget"
    if (( module_count > module_budget )); then
      echo "$linux_rg_profile module config count exceeds budget" >&2
      echo "set LINUX_RG_MODULE_BUDGET to an explicit higher value for broad builds" >&2
      exit 1
    fi
  fi
  diff -u ../config.$CARCH .config || :

  make -s kernelrelease > version
  echo "Prepared $pkgbase version $(<version)"
}

build() {
  cd $_srcname
  _linux_rg_apply_path_remap
  make all
  make -C tools/bpf/bpftool vmlinux.h feature-clang-bpf-co-re=1
  gcc $CPPFLAGS $CFLAGS $LDFLAGS -pthread \
    -o "$srcdir/linux-rg-frame" "$startdir/bench/linux-rg-frame.c"
}

_package() {
  pkgdesc="The $pkgdesc kernel and modules"
  depends=(
    coreutils
    initramfs
    kmod
    linux-firmware
  )
  optdepends=(
    "$pkgbase-headers: headers and scripts for building modules"
    'ddcutil: userspace DDC/CI monitor controls'
    'dkms: build external modules for linux-rg'
    'linux-firmware: AX211 Wi-Fi/BT and SOF firmware (also in depends)'
    'python: linux-rg-bench'
    'scx-scheds: to use sched-ext schedulers'
    'scx-tools: ASA router expert scheduler switching with scx_loader'
    'v4l2loopback-utils: utilities to control v4l2loopback devices'
    'wireless-regdb: to set the correct wireless channels of your country'
  )
  provides=(
    DDCCI-MODULE
    KSMBD-MODULE
    NTSYNC-MODULE
    V4L2LOOPBACK-MODULE
    VIRTUALBOX-GUEST-MODULES
    WIREGUARD-MODULE
  )
  replaces=(
    virtualbox-guest-modules-arch
    wireguard-arch
  )
  backup=(
    etc/dkms/ddcci.conf
    etc/dkms/v4l2loopback.conf
  )

  cd $_srcname
  local modulesdir="$pkgdir/usr/lib/modules/$(<version)"

  echo "Installing boot image..."
  # systemd expects to find the kernel here to allow hibernation
  # https://github.com/systemd/systemd/commit/edda44605f06a41fb86b7ab8128dcf99161d2344
  install -Dm644 "$(make -s image_name)" "$modulesdir/vmlinuz"

  # Used by mkinitcpio to name the kernel
  install -Dm644 "$srcdir/rgx1gen11.config" "$pkgdir/usr/share/linux-rg/profiles/rgx1gen11.config"
  install -Dm644 "$srcdir/rgam5terra.config" "$pkgdir/usr/share/linux-rg/profiles/rgam5terra.config"
  install -Dm644 "$srcdir/rgSURFLat.config" "$pkgdir/usr/share/linux-rg/profiles/rgSURFLat.config"
  install -Dm644 "$srcdir/rglat5340.config" "$pkgdir/usr/share/linux-rg/profiles/rglat5340.config"
  install -Dm644 "$srcdir/os_linux_rg.png" "$pkgdir/usr/share/linux-rg/refind/os_linux_rg.png"
  echo "$pkgbase" | install -Dm644 /dev/stdin "$modulesdir/pkgbase"

  echo "Installing modules..."
  ZSTD_CLEVEL=19 make INSTALL_MOD_PATH="$pkgdir/usr" INSTALL_MOD_STRIP=1 \
    DEPMOD=/usr/bin/true modules_install  # Pacman hooks regenerate module indices.

  install -Dm755 "$srcdir/asa-router" "$pkgdir/usr/bin/asa-router"
  install -Dm644 "$srcdir/asa-router.service" \
    "$pkgdir/usr/lib/systemd/system/asa-router.service"
  install -Dm644 "$srcdir/80-linux-rg.preset" \
    "$pkgdir/usr/lib/systemd/system-preset/80-linux-rg.preset"
  install -Dm644 "$srcdir/50-linux-rg-grokos.conf" \
    "$pkgdir/usr/lib/sysctl.d/50-linux-rg-grokos.conf"
  local linux_rg_net_profile=${LINUX_RG_PROFILE:-rgx1gen11}
  case "$linux_rg_net_profile" in
    rglat5340|rgSURFLat|rgam5terra)
      install -Dm644 "$srcdir/51-linux-rg-net-${linux_rg_net_profile}.conf" \
        "$pkgdir/usr/lib/sysctl.d/51-linux-rg-net-${linux_rg_net_profile}.conf"
      ;;
  esac
  install -Dm644 "$srcdir/51-linux-rg-net-rglat5340.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rglat5340.conf"
  install -Dm644 "$srcdir/51-linux-rg-net-rgSURFLat.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rgSURFLat.conf"
  install -Dm644 "$srcdir/51-linux-rg-net-rgam5terra.conf" \
    "$pkgdir/usr/share/linux-rg/net/51-linux-rg-net-rgam5terra.conf"
  install -Dm644 "$srcdir/80-linux-rg-grokos-sessiond.conf" \
    "$pkgdir/usr/lib/systemd/user/grokos-sessiond.service.d/linux-rg.conf"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-sessiond-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-sessiond-check"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-seat-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-seat-check"
  install -Dm755 "$startdir/scripts/linux-rg-criu-check" \
    "$pkgdir/usr/bin/linux-rg-criu-check"
  install -Dm755 "$startdir/scripts/rgx1gen11-network-policy-check" \
    "$pkgdir/usr/bin/rgx1gen11-network-policy-check"
  install -Dm755 "$startdir/scripts/linux-rg-grokos-tune-check" \
    "$pkgdir/usr/bin/linux-rg-grokos-tune-check"
  install -Dm755 "$startdir/scripts/linux-rg-asa-router-check" \
    "$pkgdir/usr/bin/linux-rg-asa-router-check"
  install -Dm755 "$startdir/scripts/linux-rg-bench" "$pkgdir/usr/bin/linux-rg-bench"
  install -Dm755 "$srcdir/linux-rg-frame" "$pkgdir/usr/lib/linux-rg/linux-rg-frame"
  install -Dm755 "$srcdir/rg-terra-power" "$pkgdir/usr/bin/rg-terra-power"
  # The check programs source this file from their own directory.
  install -Dm644 "$srcdir/linux-rg-check-lib" "$pkgdir/usr/bin/linux-rg-check-lib"
  install -Dm755 "$srcdir/rgam5terra-memory-check" "$pkgdir/usr/bin/rgam5terra-memory-check"
  install -Dm755 "$srcdir/rgam5terra-nvme-check" "$pkgdir/usr/bin/rgam5terra-nvme-check"
  install -Dm755 "$srcdir/rgam5terra-thermal-check" "$pkgdir/usr/bin/rgam5terra-thermal-check"
  install -Dm755 "$srcdir/rgx1gen11-ax211-check" "$pkgdir/usr/bin/rgx1gen11-ax211-check"
  install -Dm755 "$srcdir/rgx1gen11-memory-check" "$pkgdir/usr/bin/rgx1gen11-memory-check"
  install -Dm755 "$srcdir/rgx1gen11-pstore-check" "$pkgdir/usr/bin/rgx1gen11-pstore-check"
  install -Dm755 "$srcdir/rgx1gen11-idle-check" "$pkgdir/usr/bin/rgx1gen11-idle-check"
  install -Dm755 "$srcdir/rgx1gen11-gpu-check" "$pkgdir/usr/bin/rgx1gen11-gpu-check"
  install -Dm755 "$srcdir/rgx1gen11-sof-check" "$pkgdir/usr/bin/rgx1gen11-sof-check"
  install -Dm755 "$srcdir/rgx1gen11-nvme-check" "$pkgdir/usr/bin/rgx1gen11-nvme-check"
  install -Dm755 "$srcdir/rgx1gen11-hibernate-check" "$pkgdir/usr/bin/rgx1gen11-hibernate-check"
  install -Dm755 "$srcdir/rgx1gen11-hibernate-image-size" "$pkgdir/usr/bin/rgx1gen11-hibernate-image-size"
  install -Dm644 "$srcdir/rgx1gen11-hibernate-image-size.service" \
    "$pkgdir/usr/lib/systemd/system/rgx1gen11-hibernate-image-size.service"
  install -Dm755 "$srcdir/rgx1gen11-s0ix-preflight" "$pkgdir/usr/bin/rgx1gen11-s0ix-preflight"
  install -Dm755 "$srcdir/rgx1gen11-s0ix-tool-sync" "$pkgdir/usr/bin/rgx1gen11-s0ix-tool-sync"
  install -Dm755 "$srcdir/rgx1gen11-boot-check" "$pkgdir/usr/bin/rgx1gen11-boot-check"
  install -Dm755 "$srcdir/rgx1gen11-live-check" "$pkgdir/usr/bin/rgx1gen11-live-check"
  install -Dm644 "$srcdir/rgx1gen11-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rgx1gen11-iwlwifi.conf"
  install -Dm644 "$srcdir/rgx1gen11-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rgx1gen11-btusb.conf"
  install -Dm644 "$srcdir/rgSURFLat-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rgSURFLat-iwlwifi.conf"
  install -Dm644 "$srcdir/rgSURFLat-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rgSURFLat-btusb.conf"
  install -Dm644 "$srcdir/rglat5340-iwlwifi.conf" "$pkgdir/usr/lib/modprobe.d/rglat5340-iwlwifi.conf"
  install -Dm644 "$srcdir/rglat5340-btusb.conf" "$pkgdir/usr/lib/modprobe.d/rglat5340-btusb.conf"
  # nouveau stays available on the Intel profiles. The blacklist is the
  # rgam5terra NVIDIA install.
  if [[ $linux_rg_net_profile == rgam5terra ]]; then
    install -Dm644 "$srcdir/rgam5terra-nvidia.conf" \
      "$pkgdir/usr/lib/modprobe.d/rgam5terra-nvidia.conf"
  fi
  # dkms reads /etc/dkms/MODULE.conf after the module's own dkms.conf. These
  # files leave out the drivers that this kernel builds in its own tree.
  local driver
  for driver in DDCCI:ddcci V4L2_LOOPBACK:v4l2loopback; do
    if grep -qE "^CONFIG_${driver%%:*}=[ym]$" .config; then
      install -Dm644 "$srcdir/linux-rg-dkms-skip.conf" \
        "$pkgdir/etc/dkms/${driver#*:}.conf"
    fi
  done

  # remove build link
  rm "$modulesdir"/build
}

_package-headers() {
  pkgdesc="Headers and scripts for building modules for the $pkgdesc kernel"
  depends=(
    binutils
    glibc
    libelf
    libgcc
    openssl
    pahole
    xxhash
    zlib
    zstd
  )
  provides=(LINUX-HEADERS)

  cd $_srcname
  _linux_rg_apply_path_remap
  local builddir="$pkgdir/usr/lib/modules/$(<version)/build"

  local karch
  case $CARCH in
    x86_64) karch=x86 ;;
    *) echo "Unknown CARCH $CARCH"; exit 1 ;;
  esac

  echo "Installing build files..."
  # Module.symvers is the build's modversion table. CONFIG_MODVERSIONS=y
  # stores a real CRC there. Rewriting a CRC as 0x00000000 makes a module
  # built against this tree record that zero, and the kernel then refuses
  # the load ("disagrees about version of symbol").
  install -Dt "$builddir" -m644 .config Makefile Module.symvers System.map \
    localversion.* version vmlinux tools/bpf/bpftool/vmlinux.h
  install -Dt "$builddir/kernel" -m644 kernel/Makefile
  install -Dt "$builddir/arch/$karch" -m644 arch/$karch/Makefile
  cp -t "$builddir" -a --no-preserve=ownership scripts
  ln -srt "$builddir" "$builddir/scripts/gdb/vmlinux-gdb.py"

  if [[ $(scripts/config -s CONFIG_HAVE_STACK_VALIDATION) = y ]]; then
    install -Dt "$builddir/tools/objtool" tools/objtool/objtool
  fi

  if [[ $(scripts/config -s CONFIG_DEBUG_INFO_BTF_MODULES) = y ]]; then
    install -Dt "$builddir/tools/bpf/resolve_btfids" tools/bpf/resolve_btfids/resolve_btfids
  fi

  echo "Installing headers..."
  cp -t "$builddir" -a --no-preserve=ownership include
  cp -t "$builddir/arch/$karch" -a --no-preserve=ownership arch/$karch/include
  install -Dt "$builddir/arch/$karch/kernel" -m644 arch/$karch/kernel/asm-offsets.s

  install -Dt "$builddir/drivers/md" -m644 drivers/md/*.h
  install -Dt "$builddir/net/mac80211" -m644 net/mac80211/*.h

  # https://bugs.archlinux.org/task/13146
  install -Dt "$builddir/drivers/media/i2c" -m644 drivers/media/i2c/msp3400-driver.h

  # https://bugs.archlinux.org/task/20402
  install -Dt "$builddir/drivers/media/usb/dvb-usb" -m644 drivers/media/usb/dvb-usb/*.h
  install -Dt "$builddir/drivers/media/dvb-frontends" -m644 drivers/media/dvb-frontends/*.h
  install -Dt "$builddir/drivers/media/tuners" -m644 drivers/media/tuners/*.h

  # https://bugs.archlinux.org/task/71392
  install -Dt "$builddir/drivers/iio/common/hid-sensors" -m644 drivers/iio/common/hid-sensors/*.h

  echo "Installing KConfig files..."
  find . -name 'Kconfig*' -exec install -Dm644 {} "$builddir/{}" \;

  echo "Installing Rust files..."
  if [[ $(scripts/config -s CONFIG_RUST) = y ]]; then
    install -Dt "$builddir/rust" -m644 rust/*.rmeta
    install -Dt "$builddir/rust" rust/*.so
  fi

  echo "Installing unstripped VDSO..."
  make INSTALL_MOD_PATH="$pkgdir/usr" vdso_install \
    link=  # Suppress build-id symlinks

  echo "Removing unneeded architectures..."
  local arch
  for arch in "$builddir"/arch/*/; do
    [[ $arch = */$karch/ ]] && continue
    echo "Removing $(basename "$arch")"
    rm -r "$arch"
  done

  echo "Removing documentation..."
  rm -r "$builddir/Documentation"

  echo "Removing broken symlinks..."
  find -L "$builddir" -type l -printf 'Removing %P\n' -delete

  echo "Removing loose objects..."
  find "$builddir" -type f -name '*.o' -printf 'Removing %P\n' -delete

  echo "Stripping build tools..."
  local file
  while read -rd '' file; do
    case "$(file -Sib "$file")" in
      application/x-sharedlib\;*)      # Libraries (.so)
        strip -v $STRIP_SHARED "$file" ;;
      application/x-archive\;*)        # Libraries (.a)
        strip -v $STRIP_STATIC "$file" ;;
      application/x-executable\;*)     # Binaries
        strip -v $STRIP_BINARIES "$file" ;;
      application/x-pie-executable\;*) # Relocatable binaries
        strip -v $STRIP_SHARED "$file" ;;
    esac
  done < <(find "$builddir" -type f -perm -u+x ! -name vmlinux -print0)

  echo "Stripping vmlinux..."
  strip -v $STRIP_STATIC "$builddir/vmlinux"

  echo "Adding symlink..."
  mkdir -p "$pkgdir/usr/src"
  ln -sr "$builddir" "$pkgdir/usr/src/$pkgbase"
}

_package-docs() {
  pkgdesc="Documentation for the $pkgdesc kernel"

  cd $_srcname
  local builddir="$pkgdir/usr/lib/modules/$(<version)/build"

  echo "Installing documentation..."
  local src dst
  while read -rd '' src; do
    dst="${src#Documentation/}"
    dst="$builddir/Documentation/${dst#output/}"
    install -Dm644 "$src" "$dst"
  done < <(find Documentation -name '.*' -prune -o ! -type d -print0)

  echo "Adding symlink..."
  mkdir -p "$pkgdir/usr/share/doc"
  ln -sr "$builddir/Documentation" "$pkgdir/usr/share/doc/$pkgbase"
}

pkgname=(
  "$pkgbase"
  "$pkgbase-headers"
)
for _p in "${pkgname[@]}"; do
  eval "package_$_p() {
    $(declare -f "_package${_p#$pkgbase}")
    _package${_p#$pkgbase}
  }"
done

# vim:set ts=8 sts=2 sw=2 et:
