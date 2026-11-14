# localrepo —— 补齐镜像缺失的 Maven 构件

这个目录是一个**极小的本地 Maven 仓库**，只用来补上"官方仓库有、国内镜像没同步"的
那几个构件。它被排在 `settings.gradle` 的仓库列表**最前面**。

## 为什么需要它

阿里云 Maven 镜像对 `androidx` 是**部分同步**的：同一个版本里，`.pom` 可能已经同步
（HTTP 200），而 `.aar` 还没（HTTP 404）。

Gradle 的仓库尝试语义是：一旦某个仓库对某个构件返回 404，就认定"这个仓库没有该模块"，
**不会再往后面的仓库查**。于是即使 `google()` 配在列表里，构建依然停在：

```
Could not resolve ... androidx.ink:ink-rendering-android:1.1.0-alpha11
  > Could not find ink-rendering-android-1.1.0-alpha11.aar
    Searched in the following locations:
      https://maven.aliyun.com/repository/google/androidx/ink/...
```

（`--refresh-dependencies` 也救不回来，因为那个"不存在"的结论会被写进 Gradle 的
模块元数据缓存。）

## 现在里面有什

- `androidx/ink/ink-rendering-android/1.1.0-alpha11/`
  —— `ink-authoring` 的传递依赖。从 `dl.google.com` 原样下载的 `.aar` + `.pom`。

## 怎么补新的

```powershell
$g = "androidx/ink/ink-rendering-android/1.1.0-alpha11"
$n = "ink-rendering-android-1.1.0-alpha11"
$d = "localrepo/$g"
New-Item -ItemType Directory -Force $d
$base = "https://dl.google.com/dl/android/maven2/$g/$n"
Invoke-WebRequest "$base.aar" -OutFile "$d/$n.aar" -UseBasicParsing
Invoke-WebRequest "$base.pom" -OutFile "$d/$n.pom" -UseBasicParsing
```

补进去之后，**等镜像同步完成**就可以把这份删掉 —— 它只是过渡措施，不是长久依赖。
