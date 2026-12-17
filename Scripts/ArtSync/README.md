# 美术场景版本记录

预演团队只需要拉取本仓库的对应分支和 Git LFS 资源。地图可以在 UE 5.8 的内容浏览器中按名称搜索。

四张地图都在 **Content/Maps**。在内容浏览器的“集合”（Collections）中选择 **VP_Art_4Maps** 可以只看这四张。目录里的 L_MansLab_Master 是旧版，红眼关卡为 L_MansLab_5G_RedEye。

| 场景 | 关卡路径 |
| --- | --- |
| 林亘家客厅 | `/Game/Maps/SceneB2_LivingRoom` |
| 南星地铁 | `/Game/Maps/L_Subway_Nanxing_Film` |
| 红眼 | `/Game/Maps/L_MansLab_5G_RedEye` |
| 实验室 | `/Game/Maps/Example` |

[scenes.lock.json](scenes.lock.json) 记录美术源版本、源与目标路径和文件校验值。首次发布请将这份记录、Content 下的地图、依赖、集合及 Config/DefaultEngine.ini 一起提交。请保留客厅和红眼的两条包重定向，以便 UE 加载原有的序列引用。拉取目录变动后请重启 UE。

机位、屏幕配置和场景摆放请留在预演关卡中。需要改动底图时，请先在 UE 中制作独立副本。直接编辑关卡实例并提交、转移实例内的道具或批量重新保存导入资源，都会修改受管文件，下一次同步会提示冲突。
